#include "hook/hook_state.hpp"
#include "hook/hook_logic.hpp"

#include <MinHook.h>
#include <windows.h>

#include <atomic>
#include <cstring>

namespace sf::hook {

namespace {

using GetForegroundWindowFn      = HWND(WINAPI*)();
using GetActiveWindowFn          = HWND(WINAPI*)();
using GetFocusFn                 = HWND(WINAPI*)();
using PeekMessageWFn             = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);
using PeekMessageAFn             = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);
using GetMessageWFn              = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT);
using GetMessageAFn              = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT);
using GetAsyncKeyStateFn         = SHORT(WINAPI*)(int);
using GetKeyStateFn              = SHORT(WINAPI*)(int);
using GetKeyboardStateFn         = BOOL(WINAPI*)(PBYTE);
using ClipCursorFn               = BOOL(WINAPI*)(const RECT*);
using SetWindowPosFn             = BOOL(WINAPI*)(HWND, HWND, int, int, int, int, UINT);
using MoveWindowFn               = BOOL(WINAPI*)(HWND, int, int, int, int, BOOL);
using ShowWindowFn               = BOOL(WINAPI*)(HWND, int);
using SetWindowLongPtrWFn        = LONG_PTR(WINAPI*)(HWND, int, LONG_PTR);
using SetWindowLongPtrAFn        = LONG_PTR(WINAPI*)(HWND, int, LONG_PTR);
using GetWindowLongPtrWFn        = LONG_PTR(WINAPI*)(HWND, int);
using GetWindowLongPtrAFn        = LONG_PTR(WINAPI*)(HWND, int);
using ChangeDisplaySettingsWFn   = LONG(WINAPI*)(DEVMODEW*, DWORD);
using ChangeDisplaySettingsExWFn = LONG(WINAPI*)(LPCWSTR, DEVMODEW*, HWND, DWORD, LPVOID);
using ChangeDisplaySettingsAFn   = LONG(WINAPI*)(DEVMODEA*, DWORD);
using ChangeDisplaySettingsExAFn = LONG(WINAPI*)(LPCSTR, DEVMODEA*, HWND, DWORD, LPVOID);
using GetSystemMetricsFn         = int(WINAPI*)(int);
using GetMonitorInfoWFn          = BOOL(WINAPI*)(HMONITOR, LPMONITORINFO);
using GetMonitorInfoAFn          = BOOL(WINAPI*)(HMONITOR, LPMONITORINFO);
using SystemParametersInfoWFn    = BOOL(WINAPI*)(UINT, UINT, PVOID, UINT);
using SystemParametersInfoAFn    = BOOL(WINAPI*)(UINT, UINT, PVOID, UINT);
using EnumDisplaySettingsWFn     = BOOL(WINAPI*)(LPCWSTR, DWORD, DEVMODEW*);
using EnumDisplaySettingsExWFn   = BOOL(WINAPI*)(LPCWSTR, DWORD, DEVMODEW*, DWORD);
using EnumDisplaySettingsAFn     = BOOL(WINAPI*)(LPCSTR, DWORD, DEVMODEA*);
using EnumDisplaySettingsExAFn   = BOOL(WINAPI*)(LPCSTR, DWORD, DEVMODEA*, DWORD);

GetForegroundWindowFn      g_origGetForegroundWindow      = nullptr;
GetActiveWindowFn          g_origGetActiveWindow          = nullptr;
GetFocusFn                 g_origGetFocus                 = nullptr;
PeekMessageWFn             g_origPeekMessageW             = nullptr;
PeekMessageAFn             g_origPeekMessageA             = nullptr;
GetMessageWFn              g_origGetMessageW              = nullptr;
GetMessageAFn              g_origGetMessageA              = nullptr;
GetAsyncKeyStateFn         g_origGetAsyncKeyState         = nullptr;
GetKeyStateFn              g_origGetKeyState              = nullptr;
GetKeyboardStateFn         g_origGetKeyboardState         = nullptr;
ClipCursorFn               g_origClipCursor               = nullptr;
SetWindowPosFn             g_origSetWindowPos             = nullptr;
MoveWindowFn               g_origMoveWindow               = nullptr;
ShowWindowFn               g_origShowWindow               = nullptr;
SetWindowLongPtrWFn        g_origSetWindowLongPtrW        = nullptr;
SetWindowLongPtrAFn        g_origSetWindowLongPtrA        = nullptr;
GetWindowLongPtrWFn        g_origGetWindowLongPtrW        = nullptr;
GetWindowLongPtrAFn        g_origGetWindowLongPtrA        = nullptr;
ChangeDisplaySettingsWFn   g_origChangeDisplaySettingsW   = nullptr;
ChangeDisplaySettingsExWFn g_origChangeDisplaySettingsExW = nullptr;
ChangeDisplaySettingsAFn   g_origChangeDisplaySettingsA   = nullptr;
ChangeDisplaySettingsExAFn g_origChangeDisplaySettingsExA = nullptr;
GetSystemMetricsFn         g_origGetSystemMetrics         = nullptr;
GetMonitorInfoWFn          g_origGetMonitorInfoW          = nullptr;
GetMonitorInfoAFn          g_origGetMonitorInfoA          = nullptr;
SystemParametersInfoWFn    g_origSystemParametersInfoW    = nullptr;
SystemParametersInfoAFn    g_origSystemParametersInfoA    = nullptr;
EnumDisplaySettingsWFn     g_origEnumDisplaySettingsW     = nullptr;
EnumDisplaySettingsExWFn   g_origEnumDisplaySettingsExW   = nullptr;
EnumDisplaySettingsAFn     g_origEnumDisplaySettingsA     = nullptr;
EnumDisplaySettingsExAFn   g_origEnumDisplaySettingsExA   = nullptr;

TlsSlot g_enumDisplayTls{};
TlsSlot g_monitorInfoTls{};

struct ScopedDepth {
    const TlsSlot& slot;
    explicit ScopedDepth(const TlsSlot& s) : slot(s) { slot.set(slot.get() + 1); }
    ~ScopedDepth() { slot.set(slot.get() - 1); }
};

sf::SharedRect current_target_rect() {
    auto& st = state();
    return sf::read_live_target_rect(st.sharedCfg, st.cfg.targetRect);
}

// Estado do subclass de WndProc (intercepta direto WM_ACTIVATE / WM_ACTIVATEAPP / WM_KILLFOCUS ENVIADOS!)
CRITICAL_SECTION g_wpLock{};
bool             g_wpLockInit     = false;
HWND             g_subclassedHwnd = nullptr;
WNDPROC          g_origWndProc    = nullptr;
bool             g_origWndProcIsAnsi = false;  // true se o WndProc guardado veio do SetWindowLongPtrA (chamar com CallWindowProcA)

bool is_minimized_live();
bool is_topmost_requested();

LRESULT CALLBACK SplitForge_WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WNDPROC nextProc = nullptr;
    bool    nextIsAnsi = false;
    {
        EnterCriticalSection(&g_wpLock);
        nextProc   = g_origWndProc;
        nextIsAnsi = g_origWndProcIsAnsi;
        LeaveCriticalSection(&g_wpLock);
    }

    if (msg == WM_INPUT_DEVICE_CHANGE) {
        notify_raw_input_device_change();
    }

    if (is_active()) {
        if (has_flag(sf::HookFlag_FakeFocus)) {
            switch (msg) {
                case WM_KILLFOCUS:
                    if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->wndProcFocusBlocks);
                    return 0;
                case WM_ACTIVATE:
                    if (LOWORD(wParam) == WA_INACTIVE) {
                        if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->wndProcFocusBlocks);
                        return 0;
                    }
                    break;
                case WM_ACTIVATEAPP:
                    if (wParam == FALSE) {
                        if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->wndProcFocusBlocks);
                        return 0;
                    }
                    break;
                case WM_NCACTIVATE:
                    if (wParam == FALSE) {
                        if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->wndProcFocusBlocks);
                        return TRUE;  // Mantém o estado de quadro ativo sem notificar a desativação
                    }
                    break;
                default:
                    break;
            }
        }

        if (has_flag(sf::HookFlag_BlockKbmInput) && sf::is_gamepad_input_slot(state().cfg.assignedXInputSlot)) {
            const bool isKey   = (msg >= WM_KEYFIRST && msg <= WM_KEYLAST);
            const bool isMouse = (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST);
            if (isKey && should_block_kbm_now(false)) {
                return 0;
            }
            if (isMouse && should_block_kbm_now(true)) {
                return 0;
            }
        }
    }

    // O WndProc guardado pode ter vindo do SetWindowLongPtrA: aí o CallWindowProcA faz a tradução ANSI correta das mensagens
    LRESULT res = 0;
    if (!nextProc) {
        res = DefWindowProcW(hwnd, msg, wParam, lParam);
    } else if (nextIsAnsi) {
        res = CallWindowProcA(nextProc, hwnd, msg, wParam, lParam);
    } else {
        res = CallWindowProcW(nextProc, hwnd, msg, wParam, lParam);
    }

    // Reaplica os limites da tela dividida DEPOIS do WndProc do jogo (sobrepõe travas de proporção/tamanho do GLFW/SDL/Unity sem problema!)
    if (is_active() && has_flag(sf::HookFlag_WindowClamp) && !is_minimized_live() &&
        hwnd && hwnd == state().mainHwnd.load(std::memory_order_acquire)) {
        const sf::SharedRect tr = current_target_rect();
        if (tr.valid()) {
            if (msg == WM_WINDOWPOSCHANGING && lParam != 0) {
                auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
                if ((wp->flags & SWP_NOMOVE) == 0) {
                    wp->x = tr.x;
                    wp->y = tr.y;
                }
                if ((wp->flags & SWP_NOSIZE) == 0) {
                    wp->cx = tr.width;
                    wp->cy = tr.height;
                }
                if (is_topmost_requested() && (wp->flags & SWP_NOZORDER) == 0) {
                    wp->hwndInsertAfter = HWND_TOPMOST;
                }
            } else if (msg == WM_GETMINMAXINFO && lParam != 0) {
                auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
                mmi->ptMinTrackSize.x = 160;
                mmi->ptMinTrackSize.y = 120;
                if (mmi->ptMaxTrackSize.x < tr.width + 64)  mmi->ptMaxTrackSize.x = tr.width + 64;
                if (mmi->ptMaxTrackSize.y < tr.height + 64) mmi->ptMaxTrackSize.y = tr.height + 64;
                if (mmi->ptMaxSize.x < tr.width + 64)       mmi->ptMaxSize.x = tr.width + 64;
                if (mmi->ptMaxSize.y < tr.height + 64)      mmi->ptMaxSize.y = tr.height + 64;
            }
        }
    }

    return res;
}

void install_wndproc_subclass(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd) || !g_wpLockInit) return;
    if (!has_flag(sf::HookFlag_FakeFocus) && !has_flag(sf::HookFlag_BlockKbmInput)) return;

    EnterCriticalSection(&g_wpLock);
    if (g_subclassedHwnd == hwnd) {
        LeaveCriticalSection(&g_wpLock);
        return;
    }

    auto setWndLong = g_origSetWindowLongPtrW ? g_origSetWindowLongPtrW : &SetWindowLongPtrW;

    // Restaura a janela com subclass antiga se estiver trocando para um HWND principal mais novo/maior (ex.: splash do Unity -> principal)
    if (g_subclassedHwnd && IsWindow(g_subclassedHwnd) && g_origWndProc) {
        if (g_origWndProcIsAnsi) {
            auto setWndLongA = g_origSetWindowLongPtrA ? g_origSetWindowLongPtrA : &SetWindowLongPtrA;
            setWndLongA(g_subclassedHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origWndProc));
        } else {
            setWndLong(g_subclassedHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origWndProc));
        }
    }

    // O valor devolvido pelo SetWindowLongPtrW é sempre chamável via CallWindowProcW (o Windows devolve um thunk se a janela for ANSI)
    const LONG_PTR prev = setWndLong(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&SplitForge_WndProc));
    if (prev != 0 && prev != reinterpret_cast<LONG_PTR>(&SplitForge_WndProc)) {
        g_subclassedHwnd    = hwnd;
        g_origWndProc       = reinterpret_cast<WNDPROC>(prev);
        g_origWndProcIsAnsi = false;
        hook_log("Installed WndProc Fake Focus subclass on HWND=0x%p (origProc=0x%p).",
                 static_cast<void*>(hwnd), reinterpret_cast<void*>(g_origWndProc));
    }
    LeaveCriticalSection(&g_wpLock);
}

HWND get_or_find_own_hwnd() {
    HWND h = state().mainHwnd.load(std::memory_order_acquire);
    if (h && IsWindow(h)) return h;
    return nullptr;
}

bool is_topmost_requested() {
    auto& st = state();
    if (st.sharedCfg) {
        return load_acquire(&st.sharedCfg->topmostEnabled) != 0;
    }
    return st.cfg.coverTaskbar != 0;
}

std::atomic<ULONGLONG> g_lastMainHwndEvalMs{0};

void filter_message(LPMSG lpMsg) {
    if (!lpMsg || !is_active()) return;
    if (lpMsg->message == WM_INPUT_DEVICE_CHANGE) {
        notify_raw_input_device_change();
    }
    if (lpMsg->hwnd) {
        // Reavalia o HWND principal só em mensagens relevantes ou no máximo a cada 100 ms (não em toda mensagem de input)
        const bool isMain = (lpMsg->hwnd == state().mainHwnd.load(std::memory_order_acquire));
        const ULONGLONG now = GetTickCount64();
        if (logic::should_evaluate_main_hwnd(isMain, lpMsg->message, now,
                                             g_lastMainHwndEvalMs.load(std::memory_order_relaxed), 100)) {
            g_lastMainHwndEvalMs.store(now, std::memory_order_relaxed);
            capture_main_hwnd_if_valid(lpMsg->hwnd);
        }
    }

    if (has_flag(sf::HookFlag_FakeFocus)) {
        bool dropFocusLoss = false;
        switch (lpMsg->message) {
            case WM_ACTIVATE:
                if (LOWORD(lpMsg->wParam) == WA_INACTIVE) dropFocusLoss = true;
                break;
            case WM_ACTIVATEAPP:
                if (lpMsg->wParam == FALSE) dropFocusLoss = true;
                break;
            case WM_KILLFOCUS:
                dropFocusLoss = true;
                break;
            case WM_NCACTIVATE:
                if (lpMsg->wParam == FALSE) dropFocusLoss = true;
                break;
            default:
                break;
        }
        if (dropFocusLoss) {
            lpMsg->message = WM_NULL;
            bump_telemetry(Telemetry_FocusSpoof);
            return;
        }
    }

    if (has_flag(sf::HookFlag_BlockKbmInput) && sf::is_gamepad_input_slot(state().cfg.assignedXInputSlot)) {
        const UINT m = lpMsg->message;
        const bool isKey   = (m >= WM_KEYFIRST && m <= WM_KEYLAST);
        const bool isMouse = (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST);
        if (isKey && should_block_kbm_now(false)) {
            lpMsg->message = WM_NULL;
        } else if (isMouse && should_block_kbm_now(true)) {
            lpMsg->message = WM_NULL;
        }
    }
}

HWND WINAPI Detour_GetForegroundWindow() {
    if (is_active() && has_flag(sf::HookFlag_FakeFocus)) {
        if (HWND own = get_or_find_own_hwnd()) {
            bump_telemetry(Telemetry_FocusSpoof);
            return own;
        }
    }
    return g_origGetForegroundWindow ? g_origGetForegroundWindow() : nullptr;
}

HWND WINAPI Detour_GetActiveWindow() {
    if (is_active() && has_flag(sf::HookFlag_FakeFocus)) {
        if (HWND own = get_or_find_own_hwnd()) {
            bump_telemetry(Telemetry_FocusSpoof);
            return own;
        }
    }
    return g_origGetActiveWindow ? g_origGetActiveWindow() : nullptr;
}

HWND WINAPI Detour_GetFocus() {
    if (is_active() && has_flag(sf::HookFlag_FakeFocus)) {
        if (HWND own = get_or_find_own_hwnd()) {
            return own;
        }
    }
    return g_origGetFocus ? g_origGetFocus() : nullptr;
}

BOOL WINAPI Detour_PeekMessageW(LPMSG lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax, UINT wRemoveMsg) {
    const BOOL ok = g_origPeekMessageW ? g_origPeekMessageW(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, wRemoveMsg) : FALSE;
    if (ok && (wRemoveMsg & PM_REMOVE)) filter_message(lpMsg);
    return ok;
}

BOOL WINAPI Detour_PeekMessageA(LPMSG lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax, UINT wRemoveMsg) {
    const BOOL ok = g_origPeekMessageA ? g_origPeekMessageA(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, wRemoveMsg) : FALSE;
    if (ok && (wRemoveMsg & PM_REMOVE)) filter_message(lpMsg);
    return ok;
}

BOOL WINAPI Detour_GetMessageW(LPMSG lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax) {
    const BOOL ok = g_origGetMessageW ? g_origGetMessageW(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax) : FALSE;
    if (ok > 0) filter_message(lpMsg);
    return ok;
}

BOOL WINAPI Detour_GetMessageA(LPMSG lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax) {
    const BOOL ok = g_origGetMessageA ? g_origGetMessageA(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax) : FALSE;
    if (ok > 0) filter_message(lpMsg);
    return ok;
}

SHORT WINAPI Detour_GetAsyncKeyState(int vKey) {
    if (is_active() && should_block_kbm_now(false) &&
        !is_caller_os_or_driver_module_cached(__builtin_return_address(0))) {
        return 0;
    }
    return g_origGetAsyncKeyState ? g_origGetAsyncKeyState(vKey) : 0;
}

SHORT WINAPI Detour_GetKeyState(int nVirtKey) {
    if (is_active() && should_block_kbm_now(false) &&
        !is_caller_os_or_driver_module_cached(__builtin_return_address(0))) {
        return 0;
    }
    return g_origGetKeyState ? g_origGetKeyState(nVirtKey) : 0;
}

BOOL WINAPI Detour_GetKeyboardState(PBYTE lpKeyState) {
    if (is_active() && should_block_kbm_now(false) && lpKeyState &&
        !is_caller_os_or_driver_module_cached(__builtin_return_address(0))) {
        std::memset(lpKeyState, 0, 256);
        return TRUE;
    }
    return g_origGetKeyboardState ? g_origGetKeyboardState(lpKeyState) : FALSE;
}

BOOL WINAPI Detour_ShowWindow(HWND hWnd, int nCmdShow) {
    if (is_active() && has_flag(sf::HookFlag_WindowClamp) && !is_minimized_live() && hWnd) {
        if (nCmdShow == SW_MAXIMIZE || nCmdShow == SW_SHOWMAXIMIZED) {
            nCmdShow = SW_SHOWNORMAL;
        }
    }
    const BOOL ok = g_origShowWindow ? g_origShowWindow(hWnd, nCmdShow) : FALSE;
    if (is_active() && hWnd && nCmdShow != SW_HIDE) {
        capture_main_hwnd_if_valid(hWnd);
        if (has_flag(sf::HookFlag_WindowClamp) && !is_minimized_live() &&
            nCmdShow != SW_MINIMIZE && nCmdShow != SW_FORCEMINIMIZE && nCmdShow != SW_SHOWMINIMIZED &&
            hWnd == state().mainHwnd.load(std::memory_order_acquire)) {
            const sf::SharedRect tr = current_target_rect();
            if (tr.valid() && g_origSetWindowPos) {
                HWND z = is_topmost_requested() ? HWND_TOPMOST : HWND_NOTOPMOST;
                g_origSetWindowPos(hWnd, z, tr.x, tr.y, tr.width, tr.height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
        }
    }
    return ok;
}

LONG_PTR WINAPI Detour_SetWindowLongPtrW(HWND hWnd, int nIndex, LONG_PTR dwNewLong) {
    if (is_active() && g_wpLockInit && nIndex == GWLP_WNDPROC &&
        dwNewLong != reinterpret_cast<LONG_PTR>(&SplitForge_WndProc)) {
        EnterCriticalSection(&g_wpLock);
        if (hWnd && hWnd == g_subclassedHwnd) {
            const LONG_PTR oldProc = reinterpret_cast<LONG_PTR>(g_origWndProc);
            g_origWndProc       = reinterpret_cast<WNDPROC>(dwNewLong);
            g_origWndProcIsAnsi = false;
            LeaveCriticalSection(&g_wpLock);
            return oldProc;
        }
        LeaveCriticalSection(&g_wpLock);
    }
    return g_origSetWindowLongPtrW ? g_origSetWindowLongPtrW(hWnd, nIndex, dwNewLong) : 0;
}

LONG_PTR WINAPI Detour_SetWindowLongPtrA(HWND hWnd, int nIndex, LONG_PTR dwNewLong) {
    if (is_active() && g_wpLockInit && nIndex == GWLP_WNDPROC &&
        dwNewLong != reinterpret_cast<LONG_PTR>(&SplitForge_WndProc)) {
        EnterCriticalSection(&g_wpLock);
        if (hWnd && hWnd == g_subclassedHwnd) {
            const LONG_PTR oldProc = reinterpret_cast<LONG_PTR>(g_origWndProc);
            // A janela é Unicode desde o subclass, então o SplitForge_WndProc recebe mensagens UTF-16. Chamar a
            // WndProc ANSI crua com CallWindowProcA não converte nada (WM_SETTEXT/WM_CHAR chegavam errados).
            // Instala a ANSI de verdade por um instante e reinstala o subclass pelo SetWindowLongPtrW: o
            // Windows devolve um thunk que faz a conversão Unicode -> ANSI ao ser chamado com CallWindowProcW.
            auto setA = g_origSetWindowLongPtrA ? g_origSetWindowLongPtrA : &SetWindowLongPtrA;
            auto setW = g_origSetWindowLongPtrW ? g_origSetWindowLongPtrW : &SetWindowLongPtrW;
            setA(hWnd, GWLP_WNDPROC, dwNewLong);
            const LONG_PTR thunk = setW(hWnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&SplitForge_WndProc));
            g_origWndProc       = reinterpret_cast<WNDPROC>(thunk ? thunk : dwNewLong);
            g_origWndProcIsAnsi = (thunk == 0);
            LeaveCriticalSection(&g_wpLock);
            return oldProc;
        }
        LeaveCriticalSection(&g_wpLock);
    }
    return g_origSetWindowLongPtrA ? g_origSetWindowLongPtrA(hWnd, nIndex, dwNewLong) : 0;
}

// Depois do subclass, quem lê a WndProc tem que ver a do jogo (a mesma que o SetWindowLongPtr devolve).
// Se visse o SplitForge_WndProc, um overlay/SDL que faz old = Get...; Set...(MyProc) e chama
// CallWindowProc(old) dentro do MyProc entraria em recursão infinita (SplitForge -> MyProc -> SplitForge...).
LONG_PTR read_subclassed_wndproc(HWND hWnd, int nIndex, bool& handled) {
    handled = false;
    if (!is_active() || !g_wpLockInit || nIndex != GWLP_WNDPROC || !hWnd) return 0;
    EnterCriticalSection(&g_wpLock);
    LONG_PTR v = 0;
    if (hWnd == g_subclassedHwnd && g_origWndProc) {
        v       = reinterpret_cast<LONG_PTR>(g_origWndProc);
        handled = true;
    }
    LeaveCriticalSection(&g_wpLock);
    return v;
}

LONG_PTR WINAPI Detour_GetWindowLongPtrW(HWND hWnd, int nIndex) {
    bool handled = false;
    const LONG_PTR v = read_subclassed_wndproc(hWnd, nIndex, handled);
    if (handled) return v;
    return g_origGetWindowLongPtrW ? g_origGetWindowLongPtrW(hWnd, nIndex) : 0;
}

LONG_PTR WINAPI Detour_GetWindowLongPtrA(HWND hWnd, int nIndex) {
    bool handled = false;
    const LONG_PTR v = read_subclassed_wndproc(hWnd, nIndex, handled);
    if (handled) return v;
    return g_origGetWindowLongPtrA ? g_origGetWindowLongPtrA(hWnd, nIndex) : 0;
}

bool is_minimized_live() {
    auto& st = state();
    if (st.sharedCfg) {
        return load_acquire(&st.sharedCfg->minimized) != 0;
    }
    return false;
}

BOOL WINAPI Detour_ClipCursor(const RECT* lpRect) {
    if (is_active() && has_flag(sf::HookFlag_CursorClipClamp)) {
        if (is_minimized_live() || is_kbm_unlocked_live()) {
            if (lpRect != nullptr && g_origClipCursor) {
                g_origClipCursor(nullptr);
            }
            return TRUE;
        }
        if (sf::is_gamepad_input_slot(state().cfg.assignedXInputSlot) && lpRect != nullptr) {
            return TRUE;
        }
        const sf::SharedRect tr = current_target_rect();
        if (lpRect != nullptr && tr.valid()) {
            RECT clamped{tr.x, tr.y, tr.x + tr.width, tr.y + tr.height};
            return g_origClipCursor ? g_origClipCursor(&clamped) : TRUE;
        }
    }
    return g_origClipCursor ? g_origClipCursor(lpRect) : TRUE;
}

BOOL WINAPI Detour_SetWindowPos(HWND hWnd, HWND hWndInsertAfter, int X, int Y, int cx, int cy, UINT uFlags) {
    if (is_active() && has_flag(sf::HookFlag_WindowClamp) && !is_minimized_live()) {
        const sf::SharedRect tr = current_target_rect();
        if (tr.valid()) {
            capture_main_hwnd_if_valid(hWnd);
            if (hWnd && hWnd == state().mainHwnd.load(std::memory_order_acquire)) {
                if ((uFlags & SWP_NOMOVE) == 0) {
                    X = tr.x;
                    Y = tr.y;
                }
                if ((uFlags & SWP_NOSIZE) == 0) {
                    cx = tr.width;
                    cy = tr.height;
                }
                if (is_topmost_requested()) {
                    hWndInsertAfter = HWND_TOPMOST;
                    uFlags &= ~SWP_NOZORDER;
                }
            }
        }
    }
    return g_origSetWindowPos ? g_origSetWindowPos(hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags) : FALSE;
}

BOOL WINAPI Detour_MoveWindow(HWND hWnd, int X, int Y, int nWidth, int nHeight, BOOL bRepaint) {
    if (is_active() && has_flag(sf::HookFlag_WindowClamp) && !is_minimized_live()) {
        const sf::SharedRect tr = current_target_rect();
        if (tr.valid()) {
            capture_main_hwnd_if_valid(hWnd);
            if (hWnd && hWnd == state().mainHwnd.load(std::memory_order_acquire)) {
                X = tr.x;
                Y = tr.y;
                nWidth  = tr.width;
                nHeight = tr.height;
            }
        }
    }
    return g_origMoveWindow ? g_origMoveWindow(hWnd, X, Y, nWidth, nHeight, bRepaint) : FALSE;
}

LONG WINAPI Detour_ChangeDisplaySettingsW(DEVMODEW* lpDevMode, DWORD dwFlags) {
    if (is_active() && has_flag(sf::HookFlag_WindowClamp) && (dwFlags & CDS_FULLSCREEN)) {
        return DISP_CHANGE_SUCCESSFUL;
    }
    return g_origChangeDisplaySettingsW ? g_origChangeDisplaySettingsW(lpDevMode, dwFlags) : DISP_CHANGE_SUCCESSFUL;
}

LONG WINAPI Detour_ChangeDisplaySettingsExW(LPCWSTR lpszDeviceName, DEVMODEW* lpDevMode, HWND hwnd, DWORD dwflags, LPVOID lParam) {
    if (is_active() && has_flag(sf::HookFlag_WindowClamp) && (dwflags & CDS_FULLSCREEN)) {
        return DISP_CHANGE_SUCCESSFUL;
    }
    return g_origChangeDisplaySettingsExW
               ? g_origChangeDisplaySettingsExW(lpszDeviceName, lpDevMode, hwnd, dwflags, lParam)
               : DISP_CHANGE_SUCCESSFUL;
}

LONG WINAPI Detour_ChangeDisplaySettingsA(DEVMODEA* lpDevMode, DWORD dwFlags) {
    if (is_active() && has_flag(sf::HookFlag_WindowClamp) && (dwFlags & CDS_FULLSCREEN)) {
        return DISP_CHANGE_SUCCESSFUL;
    }
    return g_origChangeDisplaySettingsA ? g_origChangeDisplaySettingsA(lpDevMode, dwFlags) : DISP_CHANGE_SUCCESSFUL;
}

LONG WINAPI Detour_ChangeDisplaySettingsExA(LPCSTR lpszDeviceName, DEVMODEA* lpDevMode, HWND hwnd, DWORD dwflags, LPVOID lParam) {
    if (is_active() && has_flag(sf::HookFlag_WindowClamp) && (dwflags & CDS_FULLSCREEN)) {
        return DISP_CHANGE_SUCCESSFUL;
    }
    return g_origChangeDisplaySettingsExA
               ? g_origChangeDisplaySettingsExA(lpszDeviceName, lpDevMode, hwnd, dwflags, lParam)
               : DISP_CHANGE_SUCCESSFUL;
}

// --- Display virtual / falsificação de monitor (faz TODO jogo tratar sua fatia da tela como seu próprio monitor nativo!) ---

bool rect_overlaps_target(const RECT& r, const sf::SharedRect& tr) {
    const LONG trR = tr.x + tr.width;
    const LONG trB = tr.y + tr.height;
    return (r.left < trR && r.right > tr.x && r.top < trB && r.bottom > tr.y);
}

int WINAPI Detour_GetSystemMetrics(int nIndex) {
    if (is_active() && has_flag(sf::HookFlag_VirtualDisplay)) {
        const sf::SharedRect tr = current_target_rect();
        if (tr.valid()) {
            switch (nIndex) {
                case SM_CXSCREEN:
                case SM_CXFULLSCREEN:
                case SM_CXMAXIMIZED:
                    bump_telemetry(Telemetry_DisplaySpoof);
                    return tr.width;
                case SM_CYSCREEN:
                case SM_CYFULLSCREEN:
                case SM_CYMAXIMIZED:
                    bump_telemetry(Telemetry_DisplaySpoof);
                    return tr.height;
                default:
                    break;
            }
        }
    }
    return g_origGetSystemMetrics ? g_origGetSystemMetrics(nIndex) : 0;
}

void patch_monitor_info_rect(LPMONITORINFO lpmi) {
    if (!lpmi || lpmi->cbSize < sizeof(MONITORINFO)) return;
    const sf::SharedRect tr = current_target_rect();
    if (!tr.valid()) return;
    if (rect_overlaps_target(lpmi->rcMonitor, tr) || (lpmi->dwFlags & MONITORINFOF_PRIMARY) != 0) {
        lpmi->rcMonitor.left   = tr.x;
        lpmi->rcMonitor.top    = tr.y;
        lpmi->rcMonitor.right  = tr.x + tr.width;
        lpmi->rcMonitor.bottom = tr.y + tr.height;
        lpmi->rcWork           = lpmi->rcMonitor;
        bump_telemetry(Telemetry_DisplaySpoof);
    }
}

BOOL WINAPI Detour_GetMonitorInfoW(HMONITOR hMonitor, LPMONITORINFO lpmi) {
    if (g_monitorInfoTls.get() > 0 || !is_active() || !has_flag(sf::HookFlag_VirtualDisplay)) {
        return g_origGetMonitorInfoW ? g_origGetMonitorInfoW(hMonitor, lpmi) : FALSE;
    }
    ScopedDepth guard(g_monitorInfoTls);
    const BOOL ok = g_origGetMonitorInfoW ? g_origGetMonitorInfoW(hMonitor, lpmi) : FALSE;
    if (ok) patch_monitor_info_rect(lpmi);
    return ok;
}

BOOL WINAPI Detour_GetMonitorInfoA(HMONITOR hMonitor, LPMONITORINFO lpmi) {
    if (g_monitorInfoTls.get() > 0 || !is_active() || !has_flag(sf::HookFlag_VirtualDisplay)) {
        return g_origGetMonitorInfoA ? g_origGetMonitorInfoA(hMonitor, lpmi) : FALSE;
    }
    ScopedDepth guard(g_monitorInfoTls);
    const BOOL ok = g_origGetMonitorInfoA ? g_origGetMonitorInfoA(hMonitor, lpmi) : FALSE;
    if (ok) patch_monitor_info_rect(lpmi);
    return ok;
}

BOOL WINAPI Detour_SystemParametersInfoW(UINT uiAction, UINT uiParam, PVOID pvParam, UINT fWinIni) {
    if (uiAction == SPI_GETWORKAREA && pvParam && is_active() && has_flag(sf::HookFlag_VirtualDisplay)) {
        const sf::SharedRect tr = current_target_rect();
        if (tr.valid()) {
            auto* r = reinterpret_cast<RECT*>(pvParam);
            r->left   = tr.x;
            r->top    = tr.y;
            r->right  = tr.x + tr.width;
            r->bottom = tr.y + tr.height;
            bump_telemetry(Telemetry_DisplaySpoof);
            return TRUE;
        }
    }
    return g_origSystemParametersInfoW ? g_origSystemParametersInfoW(uiAction, uiParam, pvParam, fWinIni) : FALSE;
}

BOOL WINAPI Detour_SystemParametersInfoA(UINT uiAction, UINT uiParam, PVOID pvParam, UINT fWinIni) {
    if (uiAction == SPI_GETWORKAREA && pvParam && is_active() && has_flag(sf::HookFlag_VirtualDisplay)) {
        const sf::SharedRect tr = current_target_rect();
        if (tr.valid()) {
            auto* r = reinterpret_cast<RECT*>(pvParam);
            r->left   = tr.x;
            r->top    = tr.y;
            r->right  = tr.x + tr.width;
            r->bottom = tr.y + tr.height;
            bump_telemetry(Telemetry_DisplaySpoof);
            return TRUE;
        }
    }
    return g_origSystemParametersInfoA ? g_origSystemParametersInfoA(uiAction, uiParam, pvParam, fWinIni) : FALSE;
}

template <typename DevModeT>
void apply_virtual_devmode(DevModeT* dm, const sf::SharedRect& tr) {
    if (!dm) return;
    dm->dmPelsWidth  = static_cast<DWORD>(tr.width);
    dm->dmPelsHeight = static_cast<DWORD>(tr.height);
    dm->dmFields    |= DM_PELSWIDTH | DM_PELSHEIGHT;
    bump_telemetry(Telemetry_DisplaySpoof);
}

BOOL WINAPI Detour_EnumDisplaySettingsExW(LPCWSTR lpszDeviceName, DWORD iModeNum, DEVMODEW* lpDevMode, DWORD dwFlags) {
    if (g_enumDisplayTls.get() > 0 || !is_active() || !has_flag(sf::HookFlag_VirtualDisplay) || !lpDevMode) {
        return g_origEnumDisplaySettingsExW ? g_origEnumDisplaySettingsExW(lpszDeviceName, iModeNum, lpDevMode, dwFlags) : FALSE;
    }
    const sf::SharedRect tr = current_target_rect();
    if (!tr.valid()) {
        return g_origEnumDisplaySettingsExW ? g_origEnumDisplaySettingsExW(lpszDeviceName, iModeNum, lpDevMode, dwFlags) : FALSE;
    }

    ScopedDepth guard(g_enumDisplayTls);
    if (iModeNum == ENUM_CURRENT_SETTINGS || iModeNum == ENUM_REGISTRY_SETTINGS) {
        const BOOL ok = g_origEnumDisplaySettingsExW(lpszDeviceName, iModeNum, lpDevMode, dwFlags);
        if (ok) apply_virtual_devmode(lpDevMode, tr);
        return ok;
    }
    if (iModeNum == 0) {
        // Expõe nossa resolução exata da tela dividida como modo #0 para que Screen.resolutions SEMPRE a inclua!
        if (g_origEnumDisplaySettingsExW(lpszDeviceName, ENUM_CURRENT_SETTINGS, lpDevMode, dwFlags)) {
            apply_virtual_devmode(lpDevMode, tr);
            return TRUE;
        }
        return g_origEnumDisplaySettingsExW(lpszDeviceName, 0, lpDevMode, dwFlags);
    }
    return g_origEnumDisplaySettingsExW(lpszDeviceName, iModeNum - 1, lpDevMode, dwFlags);
}

BOOL WINAPI Detour_EnumDisplaySettingsW(LPCWSTR lpszDeviceName, DWORD iModeNum, DEVMODEW* lpDevMode) {
    if (g_enumDisplayTls.get() > 0 || !is_active() || !has_flag(sf::HookFlag_VirtualDisplay) || !lpDevMode) {
        return g_origEnumDisplaySettingsW ? g_origEnumDisplaySettingsW(lpszDeviceName, iModeNum, lpDevMode) : FALSE;
    }
    const sf::SharedRect tr = current_target_rect();
    if (!tr.valid()) {
        return g_origEnumDisplaySettingsW ? g_origEnumDisplaySettingsW(lpszDeviceName, iModeNum, lpDevMode) : FALSE;
    }

    ScopedDepth guard(g_enumDisplayTls);
    if (iModeNum == ENUM_CURRENT_SETTINGS || iModeNum == ENUM_REGISTRY_SETTINGS) {
        const BOOL ok = g_origEnumDisplaySettingsW(lpszDeviceName, iModeNum, lpDevMode);
        if (ok) apply_virtual_devmode(lpDevMode, tr);
        return ok;
    }
    if (iModeNum == 0) {
        if (g_origEnumDisplaySettingsW(lpszDeviceName, ENUM_CURRENT_SETTINGS, lpDevMode)) {
            apply_virtual_devmode(lpDevMode, tr);
            return TRUE;
        }
        return g_origEnumDisplaySettingsW(lpszDeviceName, 0, lpDevMode);
    }
    return g_origEnumDisplaySettingsW(lpszDeviceName, iModeNum - 1, lpDevMode);
}

BOOL WINAPI Detour_EnumDisplaySettingsExA(LPCSTR lpszDeviceName, DWORD iModeNum, DEVMODEA* lpDevMode, DWORD dwFlags) {
    if (g_enumDisplayTls.get() > 0 || !is_active() || !has_flag(sf::HookFlag_VirtualDisplay) || !lpDevMode) {
        return g_origEnumDisplaySettingsExA ? g_origEnumDisplaySettingsExA(lpszDeviceName, iModeNum, lpDevMode, dwFlags) : FALSE;
    }
    const sf::SharedRect tr = current_target_rect();
    if (!tr.valid()) {
        return g_origEnumDisplaySettingsExA ? g_origEnumDisplaySettingsExA(lpszDeviceName, iModeNum, lpDevMode, dwFlags) : FALSE;
    }

    ScopedDepth guard(g_enumDisplayTls);
    if (iModeNum == ENUM_CURRENT_SETTINGS || iModeNum == ENUM_REGISTRY_SETTINGS) {
        const BOOL ok = g_origEnumDisplaySettingsExA(lpszDeviceName, iModeNum, lpDevMode, dwFlags);
        if (ok) apply_virtual_devmode(lpDevMode, tr);
        return ok;
    }
    if (iModeNum == 0) {
        if (g_origEnumDisplaySettingsExA(lpszDeviceName, ENUM_CURRENT_SETTINGS, lpDevMode, dwFlags)) {
            apply_virtual_devmode(lpDevMode, tr);
            return TRUE;
        }
        return g_origEnumDisplaySettingsExA(lpszDeviceName, 0, lpDevMode, dwFlags);
    }
    return g_origEnumDisplaySettingsExA(lpszDeviceName, iModeNum - 1, lpDevMode, dwFlags);
}

BOOL WINAPI Detour_EnumDisplaySettingsA(LPCSTR lpszDeviceName, DWORD iModeNum, DEVMODEA* lpDevMode) {
    if (g_enumDisplayTls.get() > 0 || !is_active() || !has_flag(sf::HookFlag_VirtualDisplay) || !lpDevMode) {
        return g_origEnumDisplaySettingsA ? g_origEnumDisplaySettingsA(lpszDeviceName, iModeNum, lpDevMode) : FALSE;
    }
    const sf::SharedRect tr = current_target_rect();
    if (!tr.valid()) {
        return g_origEnumDisplaySettingsA ? g_origEnumDisplaySettingsA(lpszDeviceName, iModeNum, lpDevMode) : FALSE;
    }

    ScopedDepth guard(g_enumDisplayTls);
    if (iModeNum == ENUM_CURRENT_SETTINGS || iModeNum == ENUM_REGISTRY_SETTINGS) {
        const BOOL ok = g_origEnumDisplaySettingsA(lpszDeviceName, iModeNum, lpDevMode);
        if (ok) apply_virtual_devmode(lpDevMode, tr);
        return ok;
    }
    if (iModeNum == 0) {
        if (g_origEnumDisplaySettingsA(lpszDeviceName, ENUM_CURRENT_SETTINGS, lpDevMode)) {
            apply_virtual_devmode(lpDevMode, tr);
            return TRUE;
        }
        return g_origEnumDisplaySettingsA(lpszDeviceName, 0, lpDevMode);
    }
    return g_origEnumDisplaySettingsA(lpszDeviceName, iModeNum - 1, lpDevMode);
}

}  // namespace

void notify_main_hwnd_captured(HWND hwnd) {
    install_wndproc_subclass(hwnd);
}

bool is_own_window_real_foreground() {
    HWND own = state().mainHwnd.load(std::memory_order_acquire);
    if (!own || !IsWindow(own)) return false;
    HWND fg = g_origGetForegroundWindow ? g_origGetForegroundWindow() : GetForegroundWindow();
    if (!fg) return false;
    if (fg == own) return true;
    DWORD fgPid = 0;
    GetWindowThreadProcessId(fg, &fgPid);
    return fgPid == GetCurrentProcessId();
}

bool install_focus_and_window_hooks() {
    g_enumDisplayTls.init();
    g_monitorInfoTls.init();
    if (!g_wpLockInit) {
        InitializeCriticalSection(&g_wpLock);
        g_wpLockInit = true;
    }

    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (!u32) u32 = LoadLibraryW(L"user32.dll");
    if (!u32) return false;

    auto hook_api = [&](const char* name, void* detour, void** orig) -> bool {
        void* addr = reinterpret_cast<void*>(GetProcAddress(u32, name));
        if (!addr) return false;
        return MH_CreateHook(addr, detour, orig) == MH_OK;
    };

    if (has_flag(sf::HookFlag_FakeFocus)) {
        bool ok = false;
        ok |= hook_api("GetForegroundWindow", reinterpret_cast<void*>(&Detour_GetForegroundWindow), reinterpret_cast<void**>(&g_origGetForegroundWindow));
        ok |= hook_api("GetActiveWindow",     reinterpret_cast<void*>(&Detour_GetActiveWindow),     reinterpret_cast<void**>(&g_origGetActiveWindow));
        ok |= hook_api("GetFocus",            reinterpret_cast<void*>(&Detour_GetFocus),            reinterpret_cast<void**>(&g_origGetFocus));
        if (ok) record_active_hook_flag(sf::HookFlag_FakeFocus);
    }

    if (has_flag(sf::HookFlag_FakeFocus) || has_flag(sf::HookFlag_BlockKbmInput)) {
        hook_api("PeekMessageW",     reinterpret_cast<void*>(&Detour_PeekMessageW),     reinterpret_cast<void**>(&g_origPeekMessageW));
        hook_api("PeekMessageA",     reinterpret_cast<void*>(&Detour_PeekMessageA),     reinterpret_cast<void**>(&g_origPeekMessageA));
        hook_api("GetMessageW",      reinterpret_cast<void*>(&Detour_GetMessageW),      reinterpret_cast<void**>(&g_origGetMessageW));
        hook_api("GetMessageA",      reinterpret_cast<void*>(&Detour_GetMessageA),      reinterpret_cast<void**>(&g_origGetMessageA));
    }

    if (has_flag(sf::HookFlag_BlockKbmInput) && sf::is_gamepad_input_slot(state().cfg.assignedXInputSlot)) {
        hook_api("GetAsyncKeyState", reinterpret_cast<void*>(&Detour_GetAsyncKeyState), reinterpret_cast<void**>(&g_origGetAsyncKeyState));
        hook_api("GetKeyState",      reinterpret_cast<void*>(&Detour_GetKeyState),      reinterpret_cast<void**>(&g_origGetKeyState));
        hook_api("GetKeyboardState", reinterpret_cast<void*>(&Detour_GetKeyboardState), reinterpret_cast<void**>(&g_origGetKeyboardState));
    }

    if (has_flag(sf::HookFlag_FakeFocus) || has_flag(sf::HookFlag_BlockKbmInput) || has_flag(sf::HookFlag_WindowClamp)) {
        hook_api("ShowWindow",       reinterpret_cast<void*>(&Detour_ShowWindow),       reinterpret_cast<void**>(&g_origShowWindow));
        // Em 32 bits o user32 exporta SetWindowLongW/GetWindowLongW no lugar das versões "Ptr"
        using logic::window_long_export;
        using logic::kHookIs64;
        hook_api(window_long_export(kHookIs64, true, false),  reinterpret_cast<void*>(&Detour_SetWindowLongPtrW),reinterpret_cast<void**>(&g_origSetWindowLongPtrW));
        hook_api(window_long_export(kHookIs64, true, true),   reinterpret_cast<void*>(&Detour_SetWindowLongPtrA),reinterpret_cast<void**>(&g_origSetWindowLongPtrA));
        hook_api(window_long_export(kHookIs64, false, false), reinterpret_cast<void*>(&Detour_GetWindowLongPtrW),reinterpret_cast<void**>(&g_origGetWindowLongPtrW));
        hook_api(window_long_export(kHookIs64, false, true),reinterpret_cast<void*>(&Detour_GetWindowLongPtrA),reinterpret_cast<void**>(&g_origGetWindowLongPtrA));
    }

    if (has_flag(sf::HookFlag_CursorClipClamp)) {
        if (hook_api("ClipCursor", reinterpret_cast<void*>(&Detour_ClipCursor), reinterpret_cast<void**>(&g_origClipCursor))) {
            record_active_hook_flag(sf::HookFlag_CursorClipClamp);
        }
    }

    if (has_flag(sf::HookFlag_WindowClamp)) {
        bool ok = false;
        ok |= hook_api("SetWindowPos",             reinterpret_cast<void*>(&Detour_SetWindowPos),             reinterpret_cast<void**>(&g_origSetWindowPos));
        ok |= hook_api("MoveWindow",               reinterpret_cast<void*>(&Detour_MoveWindow),               reinterpret_cast<void**>(&g_origMoveWindow));
        ok |= hook_api("ChangeDisplaySettingsW",   reinterpret_cast<void*>(&Detour_ChangeDisplaySettingsW),   reinterpret_cast<void**>(&g_origChangeDisplaySettingsW));
        ok |= hook_api("ChangeDisplaySettingsExW", reinterpret_cast<void*>(&Detour_ChangeDisplaySettingsExW), reinterpret_cast<void**>(&g_origChangeDisplaySettingsExW));
        ok |= hook_api("ChangeDisplaySettingsA",   reinterpret_cast<void*>(&Detour_ChangeDisplaySettingsA),   reinterpret_cast<void**>(&g_origChangeDisplaySettingsA));
        ok |= hook_api("ChangeDisplaySettingsExA", reinterpret_cast<void*>(&Detour_ChangeDisplaySettingsExA), reinterpret_cast<void**>(&g_origChangeDisplaySettingsExA));
        if (ok) record_active_hook_flag(sf::HookFlag_WindowClamp);
    }

    if (has_flag(sf::HookFlag_VirtualDisplay)) {
        bool ok = false;
        ok |= hook_api("GetSystemMetrics",       reinterpret_cast<void*>(&Detour_GetSystemMetrics),       reinterpret_cast<void**>(&g_origGetSystemMetrics));
        ok |= hook_api("GetMonitorInfoW",        reinterpret_cast<void*>(&Detour_GetMonitorInfoW),        reinterpret_cast<void**>(&g_origGetMonitorInfoW));
        ok |= hook_api("GetMonitorInfoA",        reinterpret_cast<void*>(&Detour_GetMonitorInfoA),        reinterpret_cast<void**>(&g_origGetMonitorInfoA));
        ok |= hook_api("SystemParametersInfoW",  reinterpret_cast<void*>(&Detour_SystemParametersInfoW),  reinterpret_cast<void**>(&g_origSystemParametersInfoW));
        ok |= hook_api("SystemParametersInfoA",  reinterpret_cast<void*>(&Detour_SystemParametersInfoA),  reinterpret_cast<void**>(&g_origSystemParametersInfoA));
        ok |= hook_api("EnumDisplaySettingsW",   reinterpret_cast<void*>(&Detour_EnumDisplaySettingsW),   reinterpret_cast<void**>(&g_origEnumDisplaySettingsW));
        ok |= hook_api("EnumDisplaySettingsExW", reinterpret_cast<void*>(&Detour_EnumDisplaySettingsExW), reinterpret_cast<void**>(&g_origEnumDisplaySettingsExW));
        ok |= hook_api("EnumDisplaySettingsA",   reinterpret_cast<void*>(&Detour_EnumDisplaySettingsA),   reinterpret_cast<void**>(&g_origEnumDisplaySettingsA));
        ok |= hook_api("EnumDisplaySettingsExA", reinterpret_cast<void*>(&Detour_EnumDisplaySettingsExA), reinterpret_cast<void**>(&g_origEnumDisplaySettingsExA));
        if (ok) record_active_hook_flag(sf::HookFlag_VirtualDisplay);
    }

    hook_log("Installed WndProc-subclassed Fake Focus, Virtual Display & window hooks.");
    return true;
}

}  // namespace sf::hook
