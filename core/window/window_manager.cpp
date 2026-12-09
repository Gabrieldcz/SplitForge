#include "core/window/window_manager.hpp"

#include "core/diagnostics/logger.hpp"
#include "shared/utf8_util.hpp"

#include <dwmapi.h>

#include <algorithm>
#include <cmath>

namespace sf {

WindowManager* WindowManager::s_guardianInstance_ = nullptr;

namespace {

using GetDpiForMonitorFn            = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
using SetProcessDpiAwarenessContextFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);

constexpr DWORD kDwmwaWindowCornerPreference = 33;
constexpr DWORD kDwmwcpDoNotRound            = 1;

}  // namespace

bool WindowManager::rect_drifted(const RECT& actual, const SharedRect& target, int tolerancePx) {
    const int w = actual.right - actual.left;
    const int h = actual.bottom - actual.top;
    return std::abs(actual.left - target.x) > tolerancePx ||
           std::abs(actual.top - target.y) > tolerancePx ||
           std::abs(w - target.width) > tolerancePx ||
           std::abs(h - target.height) > tolerancePx;
}

WindowManager::~WindowManager() {
    stop_guardian();
    destroy_backdrops();
}

void WindowManager::enable_dpi_awareness() {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        auto fn = reinterpret_cast<SetProcessDpiAwarenessContextFn>(
            reinterpret_cast<void*>(GetProcAddress(user32, "SetProcessDpiAwarenessContext")));
        if (fn && fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
            return;
        }
    }
    SetProcessDPIAware();
}

std::vector<MonitorInfo> WindowManager::enumerate_monitors() {
    struct Ctx {
        std::vector<MonitorInfo> list;
        GetDpiForMonitorFn       getDpiFn = nullptr;
    } ctx;

    HMODULE shcore = LoadLibraryW(L"shcore.dll");
    if (shcore) {
        ctx.getDpiFn = reinterpret_cast<GetDpiForMonitorFn>(
            reinterpret_cast<void*>(GetProcAddress(shcore, "GetDpiForMonitor")));
    }

    auto cb = [](HMONITOR hMon, HDC, LPRECT, LPARAM lParam) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lParam);
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(hMon, &mi)) return TRUE;

        MonitorInfo info;
        info.index      = static_cast<int>(c->list.size());
        info.deviceName = mi.szDevice;
        info.isPrimary  = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        info.fullRect   = {
            mi.rcMonitor.left, mi.rcMonitor.top,
            mi.rcMonitor.right - mi.rcMonitor.left,
            mi.rcMonitor.bottom - mi.rcMonitor.top};
        info.workRect   = {
            mi.rcWork.left, mi.rcWork.top,
            mi.rcWork.right - mi.rcWork.left,
            mi.rcWork.bottom - mi.rcWork.top};

        if (c->getDpiFn) {
            UINT dx = 96, dy = 96;
            if (SUCCEEDED(c->getDpiFn(hMon, 0, &dx, &dy))) {
                info.dpiX = dx;
                info.dpiY = dy;
            }
        }

        info.friendlyName = "Monitor " + std::to_string(info.index + 1) +
                            " (" + std::to_string(info.fullRect.width) + "x" +
                            std::to_string(info.fullRect.height) +
                            (info.isPrimary ? ", Primary)" : ")");
        c->list.push_back(std::move(info));
        return TRUE;
    };

    EnumDisplayMonitors(nullptr, nullptr, cb, reinterpret_cast<LPARAM>(&ctx));
    if (shcore) FreeLibrary(shcore);

    std::stable_sort(ctx.list.begin(), ctx.list.end(), [](const MonitorInfo& a, const MonitorInfo& b) {
        return a.isPrimary && !b.isPrimary;
    });
    for (size_t i = 0; i < ctx.list.size(); ++i) {
        ctx.list[i].index = static_cast<int>(i);
    }
    return ctx.list;
}

HWND WindowManager::find_main_window_for_pid(DWORD targetPid) {
    if (targetPid == 0) return nullptr;
    return find_main_window_for_pids(std::vector<DWORD>{targetPid});
}

HWND WindowManager::find_main_window_for_pids(const std::vector<DWORD>& pids) {
    if (pids.empty()) return nullptr;

    struct Search {
        const std::vector<DWORD>* pids = nullptr;
        HWND  bestHwnd  = nullptr;
        int   bestScore = -1;
    } s{&pids, nullptr, -1};

    auto cb = [](HWND hwnd, LPARAM lParam) -> BOOL {
        auto* ctx = reinterpret_cast<Search*>(lParam);
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == 0 || std::find(ctx->pids->begin(), ctx->pids->end(), pid) == ctx->pids->end()) return TRUE;
        if (!IsWindowVisible(hwnd)) return TRUE;
        if (GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;

        const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if (exStyle & WS_EX_TOOLWINDOW) return TRUE;

        wchar_t cls[64]{};
        if (GetClassNameW(hwnd, cls, 64) > 0) {
            if (wcsstr(cls, L"NVOpenGLPbuffer") || wcsstr(cls, L"Pbuffer") ||
                wcsstr(cls, L"Default IME") || wcsstr(cls, L"MSCTFIME") ||
                wcsstr(cls, L"GDI+ Hook") || wcsstr(cls, L"ConsoleWindowClass")) {
                return TRUE;
            }
        }

        RECT r{};
        if (!GetWindowRect(hwnd, &r)) return TRUE;
        const int w = r.right - r.left;
        const int h = r.bottom - r.top;
        if (w < 160 || h < 120) return TRUE;

        int score = w * h / 1000;
        if (GetWindowTextLengthW(hwnd) > 0) score += 500;
        if (cls[0] != L'\0') {
            if (wcsstr(cls, L"UnityWndClass") || wcsstr(cls, L"UnrealWindow") ||
                wcsstr(cls, L"GLFW30") || wcsstr(cls, L"SDL_app") ||
                wcsstr(cls, L"Valve001") || wcsstr(cls, L"Godot_Engine") ||
                wcsstr(cls, L"grcWindow")) {
                score += 5000;
            }
        }
        if (score > ctx->bestScore) {
            ctx->bestScore = score;
            ctx->bestHwnd  = hwnd;
        }
        return TRUE;
    };

    EnumWindows(cb, reinterpret_cast<LPARAM>(&s));
    return s.bestHwnd;
}

bool WindowManager::apply_window_layout(HWND hwnd, const SharedRect& targetRect, bool stripBorders, bool coverTaskbar) {
    if (!hwnd || !IsWindow(hwnd) || !targetRect.valid()) return false;

    if (IsIconic(hwnd) || IsZoomed(hwnd)) {
        ShowWindow(hwnd, SW_RESTORE);
    }

    if (stripBorders) {
        LONG_PTR style   = GetWindowLongPtrW(hwnd, GWL_STYLE);
        LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);

        const LONG_PTR removeStyle = WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_BORDER;
        const LONG_PTR removeEx    = WS_EX_DLGMODALFRAME | WS_EX_CLIENTEDGE | WS_EX_WINDOWEDGE | WS_EX_STATICEDGE;

        const LONG_PTR newStyle   = (style & ~removeStyle) | WS_POPUP | WS_VISIBLE;
        const LONG_PTR newExStyle = (exStyle & ~removeEx);

        if (newStyle != style) {
            SetWindowLongPtrW(hwnd, GWL_STYLE, newStyle);
        }
        if (newExStyle != exStyle) {
            SetWindowLongPtrW(hwnd, GWL_EXSTYLE, newExStyle);
        }

        DWORD cornerPref = kDwmwcpDoNotRound;
        DwmSetWindowAttribute(hwnd, kDwmwaWindowCornerPreference, &cornerPref, sizeof(cornerPref));
    }

    // Definir HWND_TOPMOST eleva de forma limpa as janelas sem borda da tela dividida ACIMA da barra de tarefas do Windows 11
    // sem mexer em nenhuma configuração global da barra de tarefas no Shell/Explorer/registro!
    HWND zOrder = coverTaskbar ? HWND_TOPMOST : HWND_NOTOPMOST;
    const UINT flags = SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW;
    SetWindowPos(hwnd, zOrder, targetRect.x, targetRect.y, targetRect.width, targetRect.height, flags);

    // Segunda passada caso a remoção das bordas ou o ajuste de área cliente do GLFW/SDL tenha deslocado o retângulo externo
    RECT actualAfter{};
    if (GetWindowRect(hwnd, &actualAfter) && rect_drifted(actualAfter, targetRect)) {
        SetWindowPos(hwnd, zOrder, targetRect.x, targetRect.y, targetRect.width, targetRect.height,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }

    // Avisa a engine explicitamente do tamanho exato da área cliente após remover a borda, para swapchains e telas de UI se reescalarem
    RECT cr{};
    if (GetClientRect(hwnd, &cr)) {
        const int cw = cr.right - cr.left;
        const int ch = cr.bottom - cr.top;
        if (cw > 0 && ch > 0) {
            PostMessageW(hwnd, WM_SIZE, SIZE_RESTORED, MAKELPARAM(cw, ch));
        }
    }
    return true;
}

void WindowManager::send_fake_focus_wakeup(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    PostMessageW(hwnd, WM_NCACTIVATE, TRUE, 0);
    PostMessageW(hwnd, WM_ACTIVATEAPP, TRUE, 0);
    PostMessageW(hwnd, WM_ACTIVATE, WA_ACTIVE, 0);
    PostMessageW(hwnd, WM_SETFOCUS, 0, 0);
}

void WindowManager::set_managed_windows(const std::vector<ManagedWindow>& windows) {
    std::lock_guard<std::mutex> lock(mu_);
    managed_ = windows;
    guardianBrake_.reset();  // layout novo: corrige na hora
}

void WindowManager::clear_managed_windows() {
    std::lock_guard<std::mutex> lock(mu_);
    managed_.clear();
}

void CALLBACK WindowManager::win_event_proc(
    HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG idChild, DWORD, DWORD) {
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !hwnd) return;
    if (event != EVENT_OBJECT_LOCATIONCHANGE && event != EVENT_SYSTEM_MOVESIZEEND) return;
    if (s_guardianInstance_) {
        s_guardianInstance_->on_window_moved(hwnd);
    }
}

void WindowManager::set_guardian_paused(bool paused) {
    std::lock_guard<std::mutex> lock(mu_);
    guardianPaused_ = paused;
}

void WindowManager::on_window_moved(HWND hwnd) {
    ManagedWindow match{};
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (guardianPaused_) return;
        for (const auto& mw : managed_) {
            if (mw.hwnd == hwnd) {
                match = mw;
                found = true;
                break;
            }
        }
    }
    if (!found || !IsWindow(hwnd)) return;

    RECT actual{};
    if (GetWindowRect(hwnd, &actual) && rect_drifted(actual, match.targetRect)) {
        // Freio: jogo com tamanho mínimo maior que o pedaço da tela recusa o retângulo e cada correção gera outro
        // "moveu" (antes era um laço infinito de SetWindowPos, CPU alta e janela piscando)
        bool justBraked = false;
        bool allowed    = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            allowed = guardianBrake_.should_correct(reinterpret_cast<uintptr_t>(hwnd), GetTickCount64(), &justBraked);
        }
        if (justBraked) {
            Logger::instance().warn("Window", "Janela do jogo recusa o tamanho do layout (tamanho mínimo?); o guardião "
                                              "pausa as correções dela por alguns segundos.");
        }
        if (!allowed) return;
        apply_window_layout(hwnd, match.targetRect, match.stripBorders, match.coverTaskbar);
    }
}

void WindowManager::start_guardian() {
    if (eventHook_) return;
    s_guardianInstance_ = this;
    eventHook_ = SetWinEventHook(
        EVENT_SYSTEM_MOVESIZEEND,
        EVENT_OBJECT_LOCATIONCHANGE,
        nullptr,
        &WindowManager::win_event_proc,
        0, 0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
}

void WindowManager::stop_guardian() {
    if (eventHook_) {
        UnhookWinEvent(eventHook_);
        eventHook_ = nullptr;
    }
    if (s_guardianInstance_ == this) {
        s_guardianInstance_ = nullptr;
    }
}

bool WindowManager::register_session_hotkeys(
    HWND hostHwnd, uint32_t repoMod, uint32_t repoVk, uint32_t stopMod, uint32_t stopVk) {
    unregister_session_hotkeys(hostHwnd);
    if (!hostHwnd) return false;

    // GetLastError é lido logo após cada RegisterHotKey (chamadas seguintes sobrescreveriam o erro)
    const BOOL ok1 = RegisterHotKey(hostHwnd, kHotkeyRepositionId, repoMod | MOD_NOREPEAT, repoVk);
    const DWORD err1 = ok1 ? 0 : GetLastError();
    const BOOL ok2 = RegisterHotKey(hostHwnd, kHotkeyStopAllId, stopMod | MOD_NOREPEAT, stopVk);
    const DWORD err2 = ok2 ? 0 : GetLastError();
    const BOOL ok3 = RegisterHotKey(hostHwnd, kHotkeyToggleTopmostId, MOD_CONTROL | MOD_NOREPEAT, 'T');
    const BOOL ok4 = RegisterHotKey(hostHwnd, kHotkeyToggleAspectId, MOD_CONTROL | MOD_NOREPEAT, 'M');
    const BOOL ok5 = RegisterHotKey(hostHwnd, kHotkeyToggleKbmId, MOD_CONTROL | MOD_NOREPEAT, VK_HOME);
    const BOOL ok6 = RegisterHotKey(hostHwnd, kHotkeyToggleMinimizeId, MOD_CONTROL | MOD_NOREPEAT, VK_DOWN);
    hotkeysRegistered_ = (ok1 || ok2 || ok3 || ok4 || ok5 || ok6);
    if (!ok1) {
        Logger::instance().warn("Window", "Failed registering reposition hotkey: " + format_win32_error(err1));
    }
    if (!ok2) {
        Logger::instance().warn("Window", "Failed registering stop-all hotkey: " + format_win32_error(err2));
    }
    return ok1 && ok2;
}

void WindowManager::unregister_session_hotkeys(HWND hostHwnd) {
    if (!hostHwnd || !hotkeysRegistered_) return;
    UnregisterHotKey(hostHwnd, kHotkeyRepositionId);
    UnregisterHotKey(hostHwnd, kHotkeyStopAllId);
    UnregisterHotKey(hostHwnd, kHotkeyToggleTopmostId);
    UnregisterHotKey(hostHwnd, kHotkeyToggleAspectId);
    UnregisterHotKey(hostHwnd, kHotkeyToggleKbmId);
    UnregisterHotKey(hostHwnd, kHotkeyToggleMinimizeId);
    hotkeysRegistered_ = false;
}

void WindowManager::create_backdrops(const std::vector<SharedRect>& monitorRects, bool topmost) {
    destroy_backdrops();
    if (monitorRects.empty()) return;

    static bool s_classRegistered = false;
    static constexpr wchar_t kBackdropClass[] = L"SplitForgeSessionBackdropWnd";
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    if (!s_classRegistered) {
        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = DefWindowProcW;
        wc.hInstance     = hInst;
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = kBackdropClass;
        if (RegisterClassExW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
            s_classRegistered = true;
        }
    }
    if (!s_classRegistered) return;

    for (const auto& r : monitorRects) {
        if (!r.valid()) continue;
        HWND bd = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | (topmost ? WS_EX_TOPMOST : 0),
            kBackdropClass,
            L"",
            WS_POPUP | WS_DISABLED,
            r.x, r.y, r.width, r.height,
            nullptr, nullptr, hInst, nullptr);
        if (bd) {
            backdrops_.push_back(BackdropWindow{bd, r});
        }
    }
}

void WindowManager::update_backdrops_zorder(const std::vector<HWND>& gameHwnds, bool visible, bool topmost) {
    if (backdrops_.empty()) return;

    for (const auto& bd : backdrops_) {
        if (!bd.hwnd || !IsWindow(bd.hwnd)) continue;
        if (!visible) {
            ShowWindow(bd.hwnd, SW_HIDE);
            continue;
        }
        SetWindowPos(bd.hwnd, topmost ? HWND_TOPMOST : HWND_BOTTOM,
                     bd.rect.x, bd.rect.y, bd.rect.width, bd.rect.height,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }

    if (!visible) return;

    // Garante que TODA janela de jogo fique estritamente ACIMA do fundo preto (nunca coberta por ele!)
    HWND gameZ = topmost ? HWND_TOPMOST : HWND_TOP;
    for (HWND gh : gameHwnds) {
        if (gh && IsWindow(gh)) {
            SetWindowPos(gh, gameZ, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
        }
    }
}

void WindowManager::destroy_backdrops() {
    for (auto& bd : backdrops_) {
        if (bd.hwnd && IsWindow(bd.hwnd)) {
            DestroyWindow(bd.hwnd);
        }
    }
    backdrops_.clear();
}

}  // namespace sf
