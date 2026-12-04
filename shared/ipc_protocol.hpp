#pragma once

#include <windows.h>

#include <cstdint>
#include <string>

namespace sf {

constexpr uint32_t kIpcMagic             = 0x53504647u;  // "SPFG"
constexpr uint32_t kIpcVersion           = 11u;
constexpr size_t   kMaxPathBuf           = 520;
constexpr size_t   kMaxHidPathBuf        = 260;
constexpr size_t   kMaxBlockedHids       = 16;
constexpr size_t   kMaxLanRelayPeers     = 16;
constexpr int32_t  kMaxPlayersPerMonitor = 6;
constexpr int32_t  kMaxTotalPlayers      = 12;

// Special values for HookConfig::assignedXInputSlot / PlayerSlotConfig::xinputSlot:
//   0..3              : Dedicated XInput physical slot + paired HID/DirectInput gamepad
//   kInputSlotKbm(-1) : Keyboard + Mouse only (hides all XInput, HID, and DirectInput gamepads)
//   kInputSlotHidOnly(-2) : Dedicated HID/DirectInput gamepad beyond Windows' 4-slot XInput cap
//                           (players 5..12: XInput slots 0..3 stay hidden, only allowedHidPath/VID/PID pass!)
constexpr int32_t kInputSlotKbm     = -1;
constexpr int32_t kInputSlotHidOnly = -2;

inline bool is_gamepad_input_slot(int32_t slot) {
    return slot >= 0 || slot == kInputSlotHidOnly;
}

enum HookFlags : uint32_t {
    HookFlag_None              = 0,
    HookFlag_XInputIsolation   = 1u << 0,
    HookFlag_RawInputFilter    = 1u << 1,
    HookFlag_BlockKbmInput     = 1u << 2,
    HookFlag_FakeFocus         = 1u << 3,
    HookFlag_WindowClamp       = 1u << 4,
    HookFlag_CursorClipClamp   = 1u << 5,
    HookFlag_PathRedirect      = 1u << 6,
    HookFlag_AudioRoute        = 1u << 7,
    HookFlag_CrashHandler      = 1u << 8,
    HookFlag_BlockWinRtGamepad = 1u << 9,
    HookFlag_DirectInputFilter = 1u << 10,
    HookFlag_SteamColdClient   = 1u << 11,
    HookFlag_VirtualDisplay    = 1u << 12,
    HookFlag_PhotonRedirect    = 1u << 13,
    HookFlag_MutexIsolate      = 1u << 14,
    HookFlag_GameRegIsolate    = 1u << 15,
    HookFlag_DxgiNoFullscreen  = 1u << 16,
    HookFlag_LanSocketBridge   = 1u << 17,
    HookFlag_VirtualLoopbackIp = 1u << 18,  // Native ForceBindIP: P1=127.0.0.1, P2=127.0.0.2, P3=127.0.0.3, P4=127.0.0.4
    HookFlag_IdentityIsolate   = 1u << 19,  // Per-player GetUserNameW/A + GetComputerNameW/A + gethostname
};

struct SharedRect {
    int32_t x      = 0;
    int32_t y      = 0;
    int32_t width  = 1280;
    int32_t height = 720;

    bool valid() const { return width > 0 && height > 0; }
};

// Fixed-layout POD shared across SplitForge.exe and splitforge_hook64.dll via Named Shared Memory.
struct alignas(8) HookConfig {
    uint32_t magic       = kIpcMagic;
    uint32_t version     = kIpcVersion;
    uint32_t structSize  = sizeof(HookConfig);
    uint32_t flags       = HookFlag_None;

    uint32_t hostPid     = 0;
    uint32_t targetPid   = 0;
    int32_t  playerIndex = 0;  // 0-based
    int32_t  playerCount = 2;

    // Input isolation (XInput + RawInput HID + DirectInput8 + WinRT WGI block)
    int32_t  assignedXInputSlot = 0;  // 0..3, or -1 if keyboard/mouse only
    uint32_t stripBorders       = 1;
    uint32_t coverTaskbar       = 1;  // 1 = HWND_TOPMOST over taskbar during session
    uint16_t allowedVid         = 0;
    uint16_t allowedPid         = 0;
    uint32_t blockedHidCount    = 0;
    uint32_t steamAppId         = 0;

    // Lowercase normalized HID device path (RIDI_DEVICENAME) allowed for this instance (empty if KBM/none)
    wchar_t allowedHidPath[kMaxHidPathBuf]{};
    // Lowercase normalized HID device paths of ALL OTHER connected gamepads to hide from this instance
    wchar_t blockedHidPaths[kMaxBlockedHids][kMaxHidPathBuf]{};

    SharedRect targetRect{};

    // Redirected known folders (empty = do not redirect that specific folder)
    wchar_t redirectAppData[kMaxPathBuf]{};
    wchar_t redirectLocalAppData[kMaxPathBuf]{};
    wchar_t redirectLocalAppDataLow[kMaxPathBuf]{};
    wchar_t redirectDocuments[kMaxPathBuf]{};

    // In-process Virtual Steam Registry (ColdClient LAN without ever modifying real HKCU\Software\Valve\Steam!)
    wchar_t steamClientDll64[kMaxPathBuf]{};
    wchar_t steamClientDll32[kMaxPathBuf]{};
    wchar_t steamPathDir[kMaxPathBuf]{};
    wchar_t steamExePath[kMaxPathBuf]{};

    // Optional WASAPI render endpoint ID (empty = keep Windows default)
    wchar_t audioDeviceId[256]{};

    // In-process Photon Cloud DNS redirect target IP ("127.0.0.1" on Host PC, or Host VPN IP on Remote Guest PC)
    char     photonTargetIp[64]{};

    // Remote friend IPv4 addresses (network byte order) for native LAN Broadcast Bridge (HookFlag_LanSocketBridge)
    uint32_t lanRelayPeerCount = 0;
    uint32_t lanRelayPeerIpsNet[kMaxLanRelayPeers]{};

    // SplitForge DirectNet localhost UDP control port (0 = DirectNet tunnel inactive)
    uint16_t directTunnelCtrlPort = 0;
    // Configured gbe_fork Steam LAN listen_port base (e.g. 47584; sockets in [base..base+31] MUST NOT get forced SO_REUSEADDR!)
    uint16_t steamListenPort      = 0;

    // Native per-instance virtual loopback IPv4 (network byte order, e.g. 127.0.0.1..127.0.0.4)
    uint32_t virtualLoopbackIpNet = 0;

    // Persistent diagnostics folder outside ephemeral workspace
    wchar_t logDir[kMaxPathBuf]{};
    wchar_t instanceName[64]{};
    wchar_t gameProfileId[64]{};  // Sanitized short game ID for HKCU\Software\SplitForge\VirtualReg\<id>\P<n>

    // Live telemetry & handshake updated atomically by the injected DLL and host
    volatile LONG      rectSeq;               // seqlock for live targetRect updates (Ctrl+M / Ctrl+R)
    volatile LONG      hookInitDone;          // 0 = pending, 1 = ok, -1 = failed
    volatile LONG      activeHooksMask;       // bitmask of HookFlags that actually attached
    volatile LONG      shutdownRequested;     // set to 1 by host during teardown
    volatile LONG      topmostEnabled;        // dynamically toggleable via Ctrl+T
    volatile LONG      kbmUnlocked;           // dynamically toggleable via Ctrl+Home (allows typing room codes/chat in clicked window)
    volatile LONG      minimized;             // dynamically toggleable via Ctrl+Down (pauses WindowClamp & minimizes all screens)
    volatile LONGLONG  mainHwnd;              // HWND captured inside game process
    volatile LONG      xinputCallsCount;
    volatile LONG      rawInputDroppedCount;
    volatile LONG      winrtBlockedCount;
    volatile LONG      dinputFilteredCount;
    volatile LONG      focusSpoofCount;
    volatile LONG      wndProcFocusBlocks;
    volatile LONG      pathRedirectCount;
    volatile LONG      audioRouteCount;
    volatile LONG      steamRegRedirects;
    volatile LONG      displaySpoofCount;
    volatile LONG      photonDnsRedirects;
    volatile LONG      mutexIsolations;
    volatile LONG      gameRegRedirects;
    volatile LONG      dxgiFullscreenBlocks;
    volatile LONG      lanReuseAddrFixes;
    volatile LONG      lanBroadcastRelays;
    volatile LONG      directTunnelRelays;
    volatile LONG      virtualIpBinds;
    volatile LONG      identitySpoofs;
};

inline void write_live_target_rect(HookConfig* cfg, const SharedRect& r) {
    if (!cfg) return;
    InterlockedIncrement(&cfg->rectSeq);  // odd = write in progress
    cfg->targetRect = r;
    InterlockedIncrement(&cfg->rectSeq);  // even = stable
}

inline SharedRect read_live_target_rect(const HookConfig* sharedCfg, const SharedRect& fallback) {
    if (!sharedCfg) return fallback;
    for (int attempt = 0; attempt < 8; ++attempt) {
        const LONG s1 = InterlockedCompareExchange(const_cast<volatile LONG*>(&sharedCfg->rectSeq), 0, 0);
        if ((s1 & 1) != 0) continue;
        const SharedRect r = sharedCfg->targetRect;
        const LONG s2 = InterlockedCompareExchange(const_cast<volatile LONG*>(&sharedCfg->rectSeq), 0, 0);
        if (s1 == s2 && r.valid()) return r;
    }
    return fallback;
}

inline std::wstring make_shared_mem_name(DWORD pid) {
    return L"Local\\SplitForge_Cfg_" + std::to_wstring(pid);
}

// Pure XInput slot remapping rule (shared so unit tests validate exact DLL logic):
// Every game instance sees only index 0, mapped to the player's real physical controller slot.
inline int32_t remap_xinput_user_index(DWORD requestedIndex, int32_t assignedSlot) {
    if (assignedSlot < 0 || assignedSlot > 3) {
        return -1;
    }
    if (requestedIndex == 0) {
        return assignedSlot;
    }
    return -1;
}

}  // namespace sf
