#pragma once

#include <windows.h>

#include <cstddef>

#include <cstdint>
#include <string>

namespace sf {

constexpr uint32_t kIpcMagic             = 0x53504647u;  // "SPFG"
constexpr uint32_t kIpcVersion           = 12u;
constexpr size_t   kMaxPathBuf           = 520;
constexpr size_t   kMaxHidPathBuf        = 260;
constexpr size_t   kMaxBlockedHids       = 16;
constexpr size_t   kMaxLanRelayPeers     = 16;
constexpr int32_t  kMaxPlayersPerMonitor = 6;
constexpr int32_t  kMaxTotalPlayers      = 12;

// Valores especiais de HookConfig::assignedXInputSlot / PlayerSlotConfig::xinputSlot:
//   0..3              : Slot físico de XInput dedicado + gamepad HID/DirectInput pareado
//   kInputSlotKbm(-1) : Só teclado + mouse (esconde todos os gamepads de XInput, HID e DirectInput)
//   kInputSlotHidOnly(-2) : Gamepad HID/DirectInput dedicado além do limite de 4 slots de XInput do Windows
//                           (jogadores 5..12: os slots 0..3 de XInput ficam ocultos, só passam allowedHidPath/VID/PID!)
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
    HookFlag_VirtualLoopbackIp = 1u << 18,  // ForceBindIP nativo: P1=127.0.0.1, P2=127.0.0.2, P3=127.0.0.3, P4=127.0.0.4
    HookFlag_IdentityIsolate   = 1u << 19,  // GetUserNameW/A + GetComputerNameW/A + gethostname por jogador
};

struct SharedRect {
    int32_t x      = 0;
    int32_t y      = 0;
    int32_t width  = 1280;
    int32_t height = 720;

    bool valid() const { return width > 0 && height > 0; }
};

// POD de layout fixo compartilhado entre SplitForge.exe e splitforge_hook64.dll via Named Shared Memory.
struct alignas(8) HookConfig {
    uint32_t magic       = kIpcMagic;
    uint32_t version     = kIpcVersion;
    uint32_t structSize  = sizeof(HookConfig);
    uint32_t flags       = HookFlag_None;

    uint32_t hostPid     = 0;
    uint32_t targetPid   = 0;
    int32_t  playerIndex = 0;  // começa em 0
    int32_t  playerCount = 2;

    // Isolamento de entrada (XInput + RawInput HID + DirectInput8 + bloqueio do WinRT WGI)
    int32_t  assignedXInputSlot = 0;  // 0..3, ou -1 se for só teclado/mouse
    uint32_t stripBorders       = 1;
    uint32_t coverTaskbar       = 1;  // 1 = HWND_TOPMOST por cima da barra de tarefas durante a sessão
    uint16_t allowedVid         = 0;
    uint16_t allowedPid         = 0;
    uint32_t blockedHidCount    = 0;
    uint32_t steamAppId         = 0;

    // Caminho de dispositivo HID normalizado em minúsculas (RIDI_DEVICENAME) permitido para esta instância (vazio se for teclado e mouse/nenhum)
    wchar_t allowedHidPath[kMaxHidPathBuf]{};
    // Caminhos de dispositivo HID normalizados em minúsculas de TODOS OS OUTROS gamepads conectados, a esconder desta instância
    wchar_t blockedHidPaths[kMaxBlockedHids][kMaxHidPathBuf]{};

    SharedRect targetRect{};

    // Pastas conhecidas redirecionadas (vazio = não redirecionar aquela pasta)
    wchar_t redirectAppData[kMaxPathBuf]{};
    wchar_t redirectLocalAppData[kMaxPathBuf]{};
    wchar_t redirectLocalAppDataLow[kMaxPathBuf]{};
    wchar_t redirectDocuments[kMaxPathBuf]{};

    // Registro virtual do Steam dentro do processo (LAN com ColdClient sem nunca modificar o HKCU\Software\Valve\Steam real!)
    wchar_t steamClientDll64[kMaxPathBuf]{};
    wchar_t steamClientDll32[kMaxPathBuf]{};
    wchar_t steamPathDir[kMaxPathBuf]{};
    wchar_t steamExePath[kMaxPathBuf]{};

    // ID opcional do endpoint de renderização WASAPI (vazio = manter o padrão do Windows)
    wchar_t audioDeviceId[256]{};

    // IP de destino do redirecionamento de DNS do Photon Cloud dentro do processo ("127.0.0.1" no PC host, ou o IP de VPN do host no PC do convidado remoto)
    char     photonTargetIp[64]{};

    // Endereços IPv4 dos amigos remotos (ordem de bytes de rede) para a ponte nativa de broadcast LAN (HookFlag_LanSocketBridge)
    uint32_t lanRelayPeerCount = 0;
    uint32_t lanRelayPeerIpsNet[kMaxLanRelayPeers]{};

    // Porta UDP de controle em localhost do SplitForge DirectNet (0 = túnel DirectNet inativo)
    uint16_t directTunnelCtrlPort = 0;
    // Base da listen_port de LAN do Steam configurada no gbe_fork (ex.: 47584; sockets em [base..base+31] NÃO PODEM receber SO_REUSEADDR forçado!)
    uint16_t steamListenPort      = 0;

    // IPv4 de loopback virtual nativo por instância (ordem de bytes de rede, ex.: 127.0.0.1..127.0.0.4)
    uint32_t virtualLoopbackIpNet = 0;

    // Pasta de diagnóstico persistente, fora do workspace temporário
    wchar_t logDir[kMaxPathBuf]{};
    wchar_t instanceName[64]{};
    wchar_t gameProfileId[64]{};  // ID curto e higienizado do jogo para HKCU\Software\SplitForge\VirtualReg\<id>\P<n>

    // Telemetria ao vivo e handshake atualizados de forma atômica pela DLL injetada e pelo host
    volatile LONG      rectSeq;               // seqlock para atualizações ao vivo do targetRect (Ctrl+M / Ctrl+R)
    volatile LONG      hookInitDone;          // 0 = pendente, 1 = ok, -1 = falhou
    volatile LONG      activeHooksMask;       // máscara de bits das HookFlags que de fato foram instaladas
    volatile LONG      shutdownRequested;     // definido como 1 pelo host durante o encerramento
    volatile LONG      topmostEnabled;        // alternável ao vivo via Ctrl+T
    volatile LONG      kbmUnlocked;           // alternável ao vivo via Ctrl+Home (permite digitar códigos de sala/chat na janela clicada)
    volatile LONG      minimized;             // alternável ao vivo via Ctrl+Down (pausa o WindowClamp e minimiza todas as telas)
    alignas(8) volatile LONGLONG mainHwnd;    // HWND capturado dentro do processo do jogo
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
    // seqlock das atualizações ao vivo de allowedHidPath/allowedVid/allowedPid/blockedHidPaths/blockedHidCount
    // (controle reconectado). Mesmo esquema do rectSeq: ímpar = escrita em andamento, par = estável.
    volatile LONG      hidConfigSeq;
};

// A DLL de 32 bits lê a mesma memória que o SplitForge (64 bits): o único campo de 8 bytes fica alinhado a 8 nas
// duas arquiteturas, e todo o resto é de tamanho fixo. Assim o layout é idêntico (conferido com -m32 e -m64).
static_assert(offsetof(HookConfig, mainHwnd) % 8 == 0, "HookConfig: mainHwnd precisa ficar alinhado a 8");
static_assert(sizeof(HookConfig) % 8 == 0, "HookConfig: tamanho multiplo de 8 nas duas arquiteturas");

inline void write_live_target_rect(HookConfig* cfg, const SharedRect& r) {
    if (!cfg) return;
    InterlockedIncrement(&cfg->rectSeq);  // ímpar = escrita em andamento
    cfg->targetRect = r;
    InterlockedIncrement(&cfg->rectSeq);  // par = estável
}

inline SharedRect read_live_target_rect(const HookConfig* sharedCfg, const SharedRect& fallback) {
    if (!sharedCfg) return fallback;
    // Último retângulo ao vivo lido por esta thread: se o SplitForge estiver no meio de uma gravação, fica com ele
    // (antes voltava ao retângulo do lançamento e a janela pulava para o layout antigo por um instante)
    thread_local const HookConfig* lastCfg = nullptr;
    thread_local SharedRect        lastGood{0, 0, 0, 0};
    for (int attempt = 0; attempt < 8; ++attempt) {
        const LONG s1 = InterlockedCompareExchange(const_cast<volatile LONG*>(&sharedCfg->rectSeq), 0, 0);
        if ((s1 & 1) != 0) {
            YieldProcessor();
            continue;
        }
        const SharedRect r = sharedCfg->targetRect;
        const LONG s2 = InterlockedCompareExchange(const_cast<volatile LONG*>(&sharedCfg->rectSeq), 0, 0);
        if (s1 == s2 && r.valid()) {
            lastCfg  = sharedCfg;
            lastGood = r;
            return r;
        }
    }
    if (lastCfg == sharedCfg && lastGood.valid()) return lastGood;
    return fallback;
}

inline std::wstring make_shared_mem_name(DWORD pid) {
    return L"Local\\SplitForge_Cfg_" + std::to_wstring(pid);
}

// Regra pura de remapeamento de slot de XInput (compartilhada para que os testes unitários validem a lógica exata da DLL):
// Cada instância do jogo enxerga só o índice 0, mapeado para o slot do controle físico real do jogador.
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
