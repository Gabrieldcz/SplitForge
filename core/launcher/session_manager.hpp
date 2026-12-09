#pragma once

#include "core/input/device_manager.hpp"
#include "core/library/game_library.hpp"
#include "core/network/direct_tunnel.hpp"
#include "core/patcher/backup_journal.hpp"
#include "core/photon/photon_server.hpp"
#include "core/profile/game_profile.hpp"
#include "core/window/window_manager.hpp"
#include "core/workspace/workspace_builder.hpp"
#include "shared/ipc_protocol.hpp"

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace sf {

struct PlayerSlotConfig {
    int          playerIndex    = 0;
    int          monitorIndex   = 0;   // Monitor físico alvo (base 0, até 6 jogadores por monitor)
    std::string  nickname       = "Player1";
    int          xinputSlot     = 0;   // 0..3 XInput, -1 só teclado e mouse, -2 gamepad só HID/DirectInput (P5..P12)
    std::wstring hidDevicePath;        // RIDI_DEVICENAME exato, em minúsculas, do gamepad físico atribuído
    uint16_t     hidVid         = 0;
    uint16_t     hidPid         = 0;
    std::string  hidProductName;
    std::wstring audioDeviceId;        // Vazio = padrão do sistema Windows
    SharedRect   targetRect{};         // Retângulo de exibição ativo (ajustado à proporção ou slot inteiro)
    SharedRect   fullSlotRect{};       // Slot dividido bruto, sem corte (para alternar ao vivo com Ctrl+M)
    SharedRect   safeMenuRect{};       // Retângulo 16:9 seguro para menus dentro de fullSlotRect (para alternar ao vivo com Ctrl+M)
};

// Memória compartilhada de um processo FILHO do jogo (ex.: launcher que abre o executável real) que recebeu o hook depois
struct ChildHookCtx {
    DWORD       pid        = 0;
    HANDLE      hSharedMem = nullptr;
    HookConfig* cfg        = nullptr;
    std::atomic<bool> injected{false};
    ~ChildHookCtx();
};

struct ActiveInstance {
    PlayerSlotConfig  slot;
    InstanceWorkspace workspace;
    DWORD             pid            = 0;
    HANDLE            hProcess       = nullptr;
    HANDLE            hSharedMem     = nullptr;
    HookConfig*       sharedCfg      = nullptr;
    HWND              hwnd               = nullptr;
    uint64_t          lastWindowProbeTick = 0;
    bool              hookInjected       = false;
    bool              alive              = false;
    bool              layoutApplied      = false;
    bool              rootExited         = false;  // O processo lançado saiu (pode ser só o launcher; os filhos continuam)
    std::set<DWORD>   familyPids;                  // PID lançado + descendentes já vistos dentro do job da sessão
    std::vector<DWORD> liveChildPids;              // Descendentes ainda vivos na última consulta do job
    std::set<DWORD>   hookAttemptedPids;           // Filhos em que já tentamos injetar o hook
    std::vector<std::shared_ptr<ChildHookCtx>> childHooks;
    // Controle atribuído (para reencontrar o MESMO controle quando ele reconecta com outro caminho)
    std::wstring      allowedHidLower;
    uint16_t          allowedVid         = 0;
    uint16_t          allowedPid         = 0;
    std::wstring      allowedSerial;
};

struct InstanceTelemetry {
    int         playerIndex     = 0;
    std::string nickname;
    DWORD       pid             = 0;
    bool        alive           = false;
    bool        hookInjected    = false;
    bool        windowFound     = false;
    uint32_t    activeHooks     = 0;
    long        xinputCalls     = 0;
    long        rawInputDrops   = 0;
    long        winrtBlocks     = 0;
    long        dinputFilters   = 0;
    long        focusSpoofs     = 0;
    long        wndProcBlocks   = 0;
    long        pathRedirects   = 0;
    long        audioRoutes     = 0;
    long        steamRegRedirects = 0;
    long        displaySpoofs   = 0;
    long        photonDnsRedirects = 0;
    long        mutexIsolations = 0;
    long        gameRegRedirects = 0;
    long        dxgiFullscreenBlocks = 0;
    long        lanReuseAddrFixes = 0;
    long        lanBroadcastRelays = 0;
    long        virtualIpBinds = 0;
    long        identitySpoofs = 0;
};

class SessionManager {
public:
    SessionManager();
    ~SessionManager();

    bool is_running() const { return running_; }
    bool is_topmost_active() const { return topmostActive_; }
    bool is_aspect_toggled() const { return aspectToggled_; }
    bool is_kbm_unlocked() const { return kbmUnlocked_; }
    bool is_minimized() const { return minimized_; }

    void set_direct_tunnel(DirectTunnel* tunnel) { directTunnel_ = tunnel; }

    using ProgressCallback = std::function<void(const std::string& stepText, float fraction)>;

    bool start_session(const GameEntry& game,
                       const GameProfile& profile,
                       const AppSettings& settings,
                       const std::vector<PlayerSlotConfig>& players,
                       const std::vector<HidGamepadInfo>& allConnectedGamepads,
                       bool coverTaskbar,
                       const std::filesystem::path& hookDllPath,
                       HWND hostHwnd,
                       std::string* outErr = nullptr,
                       const ProgressCallback& progressCb = {});

    // Divisão thread-safe: start_session/stop_session podem rodar numa thread de trabalho,
    // enquanto attach/detach_ui_thread_hooks rodam na thread do loop de mensagens Win32 da UI!
    void attach_ui_thread_hooks(HWND hostHwnd, const AppSettings& settings);
    void detach_ui_thread_hooks(HWND hostHwnd);

    void tick();
    void reposition_all();
    void toggle_topmost();
    void toggle_menu_aspect_mode();
    void toggle_kbm_unlock();
    void toggle_minimize_all();
    void stop_session();

    std::vector<InstanceTelemetry> get_telemetry() const;
    photon::PhotonServerStats      get_photon_stats() const { return photonServer_.get_stats(); }
    std::filesystem::path current_session_log_dir() const { return sessionLogDir_; }

    // Só para os testes: troca as instâncias (sem processos) e aplica uma lista de controles como se viesse do Windows
    void test_set_instances(std::vector<ActiveInstance> v) { instances_ = std::move(v); }
    void test_set_running(bool r) { running_ = r; }
    // Todos os jogos fecharam sozinhos: quem chama o tick() deve encerrar a sessão (em segundo plano)
    bool natural_end_pending() const { return running_ && naturalEndPending_; }
    void test_apply_hid_list(const std::vector<HidGamepadInfo>& pads) { apply_hid_device_list(pads); }
    void test_refresh_families() { refresh_instance_families(); }
    // Quantas fotos de todos os processos do Windows (CreateToolhelp32Snapshot) a sessão já tirou
    static uint64_t process_snapshot_count();

private:
    void       cleanup_instance_handles(ActiveInstance& inst);
    SharedRect active_rect_for(const PlayerSlotConfig& slot) const;
    void       stop_session_internal(DWORD graceMs);
    std::vector<DWORD> query_job_pids() const;
    void       refresh_instance_families();
    std::set<DWORD> seenJobPids_;  // PIDs do job já conferidos na foto de processos (só PID novo pede outra foto)
    void       maybe_hook_child(ActiveInstance& inst, DWORD childPid);
    void       poll_hid_reconnects();
    void       apply_hid_device_list(const std::vector<HidGamepadInfo>& pads);
    void       rewrite_hid_block_lists(const std::vector<HidGamepadInfo>& pads);

    bool                        running_          = false;
    bool                        naturalEndPending_ = false;  // todos saíram; o encerramento fica com quem chama o tick
    bool                        keepSaves_        = true;
    bool                        useGuardian_      = true;
    bool                        topmostActive_    = true;
    bool                        minimized_        = false;
    DirectTunnel*               directTunnel_     = nullptr;
    bool                        aspectToggled_    = false;
    bool                        kbmUnlocked_      = false;
    bool                        backdropShown_    = false;
    HWND                        hostHwnd_         = nullptr;
    HANDLE                      hJob_             = nullptr;
    std::filesystem::path       sessionLogDir_;
    BackupJournal               journal_;
    WindowManager               windowMgr_;
    photon::PhotonLocalServer   photonServer_;
    std::vector<SharedRect>     backdropMonitors_;
    std::vector<ActiveInstance> instances_;
    uint64_t                    lastEnforceTick_  = 0;
    uint64_t                    sessionStartTick_ = 0;
    uint64_t                    lastFamilyTick_   = 0;
    uint64_t                    lastHidPollTick_  = 0;
    uint64_t                    hidSignature_     = 0;
    // Todos os controles já vistos nesta sessão (caminho em minúsculas): as listas de bloqueio saem daqui, para uma
    // leitura vazia ou incompleta da lista do Windows nunca liberar o controle de um jogador para os outros
    std::map<std::wstring, HidGamepadInfo> knownHidPads_;
    DWORD                       closeGraceMs_     = 15000;
    bool                        canInjectChildren_ = false;
    std::filesystem::path       hookDllPath_;
    std::mutex                  childThreadsMu_;
    std::vector<std::thread>    childInjectThreads_;
};

}  // namespace sf
