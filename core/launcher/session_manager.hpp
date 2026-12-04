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

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace sf {

struct PlayerSlotConfig {
    int          playerIndex    = 0;
    int          monitorIndex   = 0;   // Target physical monitor (0-based, up to 6 players per monitor)
    std::string  nickname       = "Player1";
    int          xinputSlot     = 0;   // 0..3 XInput, -1 KBM only, -2 HID/DirectInput-only gamepad (P5..P12)
    std::wstring hidDevicePath;        // Exact lowercase RIDI_DEVICENAME of assigned physical gamepad
    uint16_t     hidVid         = 0;
    uint16_t     hidPid         = 0;
    std::string  hidProductName;
    std::wstring audioDeviceId;        // Empty = Windows System Default
    SharedRect   targetRect{};         // Active display rect (aspect-fitted or full slot)
    SharedRect   fullSlotRect{};       // Uncropped raw split slot (for live Ctrl+M toggle)
    SharedRect   safeMenuRect{};       // 16:9 menu-safe rect inside fullSlotRect (for live Ctrl+M toggle)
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

    // Thread-safe split: start_session/stop_session may run on a worker thread,
    // while attach/detach_ui_thread_hooks run on the Win32 UI message-loop thread!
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

private:
    void       cleanup_instance_handles(ActiveInstance& inst);
    SharedRect active_rect_for(const PlayerSlotConfig& slot) const;

    bool                        running_          = false;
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
};

}  // namespace sf
