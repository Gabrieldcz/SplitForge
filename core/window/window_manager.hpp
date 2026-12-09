#pragma once

#include "shared/layout_math.hpp"

#include <windows.h>

#include <cstdint>
#include <map>
#include <mutex>
#include <vector>

namespace sf {

struct ManagedWindow {
    DWORD      pid          = 0;
    HWND       hwnd         = nullptr;
    SharedRect targetRect{};
    bool       stripBorders = true;
    bool       coverTaskbar = true;
};

// Freio do guardião de janelas: quantas correções seguidas uma janela pode levar antes de o guardião desistir por um
// tempo (jogo com tamanho mínimo maior que o pedaço da tela: cada correção gera outro "moveu" e vira laço infinito)
class GuardianBrake {
public:
    static constexpr uint64_t kWindowMs  = 2000;   // janela de contagem
    static constexpr int      kMaxInWin  = 6;      // correções permitidas nela
    static constexpr uint64_t kBackoffMs = 10000;  // pausa depois de estourar

    // true = pode corrigir agora. Estourou: desiste por kBackoffMs (justBraked fica true na primeira vez, para o log)
    bool should_correct(uintptr_t windowKey, uint64_t nowMs, bool* justBraked = nullptr) {
        if (justBraked) *justBraked = false;
        if (entries_.size() > 64) {
            for (auto it = entries_.begin(); it != entries_.end();) {
                it = (nowMs - it->second.windowStart > 60000 && nowMs >= it->second.blockedUntil) ? entries_.erase(it) : std::next(it);
            }
        }
        Entry& e = entries_[windowKey];
        if (nowMs < e.blockedUntil) return false;
        if (e.windowStart == 0 || nowMs - e.windowStart >= kWindowMs) {
            e.windowStart = nowMs;
            e.count       = 0;
        }
        if (++e.count > kMaxInWin) {
            e.blockedUntil = nowMs + kBackoffMs;
            e.windowStart  = 0;
            if (justBraked) *justBraked = true;
            return false;
        }
        return true;
    }
    void reset() { entries_.clear(); }

private:
    struct Entry {
        uint64_t windowStart  = 0;
        int      count        = 0;
        uint64_t blockedUntil = 0;
    };
    std::map<uintptr_t, Entry> entries_;
};

class WindowManager {
public:
    WindowManager() = default;
    ~WindowManager();

    static void enable_dpi_awareness();
    static std::vector<MonitorInfo> enumerate_monitors();
    static HWND find_main_window_for_pid(DWORD targetPid);
    // Procura a melhor janela principal entre VÁRIOS PIDs (launcher + processo real do jogo dentro do mesmo job)
    static HWND find_main_window_for_pids(const std::vector<DWORD>& pids);

    // Tolerância única (px) para considerar que uma janela saiu do lugar (guardião e tick da sessão usam a mesma)
    static constexpr int kDriftTolerancePx = 3;
    static bool rect_drifted(const RECT& actual, const SharedRect& target, int tolerancePx = kDriftTolerancePx);

    // Remove bordas de título/redimensionamento, tira os cantos arredondados do Win11, posiciona em targetRect
    // e eleva para HWND_TOPMOST quando coverTaskbar=true (escondendo a barra de tarefas do Win11 sem nenhuma mudança global!)
    static bool apply_window_layout(HWND hwnd, const SharedRect& targetRect, bool stripBorders, bool coverTaskbar);

    // Envia mensagens sintéticas de ativação para que instâncias em segundo plano acordem achando que têm o foco
    static void send_fake_focus_wakeup(HWND hwnd);

    void set_managed_windows(const std::vector<ManagedWindow>& windows);
    void clear_managed_windows();
    void start_guardian();
    void stop_guardian();
    void set_guardian_paused(bool paused);

    // Fundo Win32 preto puro e sem custo atrás das janelas com tarjas da tela dividida (só na thread de UI!)
    void create_backdrops(const std::vector<SharedRect>& monitorRects, bool topmost);
    void update_backdrops_zorder(const std::vector<HWND>& gameHwnds, bool visible, bool topmost);
    void destroy_backdrops();

    // Atalhos globais com escopo da sessão (ligados ao HWND do host)
    static constexpr int kHotkeyRepositionId     = 0x534601;
    static constexpr int kHotkeyStopAllId        = 0x534602;
    static constexpr int kHotkeyToggleTopmostId  = 0x534603;
    static constexpr int kHotkeyToggleAspectId   = 0x534604;
    static constexpr int kHotkeyToggleKbmId      = 0x534605;
    static constexpr int kHotkeyToggleMinimizeId = 0x534606;
    bool register_session_hotkeys(HWND hostHwnd, uint32_t repoMod, uint32_t repoVk, uint32_t stopMod, uint32_t stopVk);
    void unregister_session_hotkeys(HWND hostHwnd);

private:
    static void CALLBACK win_event_proc(
        HWINEVENTHOOK hHook, DWORD event, HWND hwnd, LONG idObject, LONG idChild,
        DWORD dwEventThread, DWORD dwmsEventTime);

    void on_window_moved(HWND hwnd);

    struct BackdropWindow {
        HWND       hwnd = nullptr;
        SharedRect rect{};
    };

    mutable std::mutex          mu_;
    std::vector<ManagedWindow>  managed_;
    std::vector<BackdropWindow> backdrops_;
    HWINEVENTHOOK               eventHook_         = nullptr;
    bool                        guardianPaused_    = false;
    GuardianBrake               guardianBrake_;  // protegido por mu_
    bool                        hotkeysRegistered_ = false;
    static WindowManager*       s_guardianInstance_;
};

}  // namespace sf
