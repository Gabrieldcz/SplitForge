#include "hook/hook_state.hpp"
#include "hook/hook_logic.hpp"

#include "shared/utf8_util.hpp"

#include <MinHook.h>
#include <mmsystem.h>
#include <objbase.h>
#include <windows.h>
#include <xinput.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace sf::hook {

namespace {

// ============================================================================
// 1. HOOKS DE XINPUT (xinput1_4, xinput1_3, xinput9_1_0, xinputuap, ordinal 100)
// ============================================================================
using XInputGetStateFn              = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using XInputGetStateExFn            = DWORD(WINAPI*)(DWORD, void*);
using XInputSetStateFn              = DWORD(WINAPI*)(DWORD, XINPUT_VIBRATION*);
using XInputGetCapabilitiesFn       = DWORD(WINAPI*)(DWORD, DWORD, XINPUT_CAPABILITIES*);
using XInputGetBatteryInformationFn = DWORD(WINAPI*)(DWORD, BYTE, XINPUT_BATTERY_INFORMATION*);
using XInputGetKeystrokeFn          = DWORD(WINAPI*)(DWORD, DWORD, PXINPUT_KEYSTROKE);
// Ordinal 108 do xinput1_4 (não documentado, usado pelo SDL2/SDL3 para ler VID/PID): (1, userIndex, flags, XINPUT_CAPABILITIES_EX*)
using XInputGetCapabilitiesExFn     = DWORD(WINAPI*)(DWORD, DWORD, DWORD, void*);

constexpr size_t kMaxXInputMods = 4;

struct XInputSlotHooks {
    HMODULE                       module           = nullptr;
    XInputGetStateFn              origGetState     = nullptr;
    XInputGetStateExFn            origGetStateEx   = nullptr;
    XInputSetStateFn              origSetState     = nullptr;
    XInputGetCapabilitiesFn       origGetCaps      = nullptr;
    XInputGetBatteryInformationFn origGetBattery   = nullptr;
    XInputGetKeystrokeFn          origGetKeystroke = nullptr;
    XInputGetCapabilitiesExFn     origGetCapsEx    = nullptr;
};

XInputSlotHooks  g_xi[kMaxXInputMods]{};
CRITICAL_SECTION g_xiLock{};
bool             g_xiLockInit = false;

template <size_t Idx>
DWORD WINAPI Detour_XInputGetState(DWORD dwUserIndex, XINPUT_STATE* pState) {
    auto fn = g_xi[Idx].origGetState;
    if (!fn) return ERROR_DEVICE_NOT_CONNECTED;
    if (!is_active() || !has_flag(sf::HookFlag_XInputIsolation)) {
        return fn(dwUserIndex, pState);
    }
    bump_telemetry(Telemetry_XInputCalls);
    const int32_t mapped = sf::remap_xinput_user_index(dwUserIndex, state().cfg.assignedXInputSlot);
    if (mapped < 0) {
        if (pState) std::memset(pState, 0, sizeof(XINPUT_STATE));
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    return fn(static_cast<DWORD>(mapped), pState);
}

template <size_t Idx>
DWORD WINAPI Detour_XInputGetStateEx(DWORD dwUserIndex, void* pState) {
    auto fn = g_xi[Idx].origGetStateEx;
    if (!fn) return ERROR_DEVICE_NOT_CONNECTED;
    if (!is_active() || !has_flag(sf::HookFlag_XInputIsolation)) {
        return fn(dwUserIndex, pState);
    }
    bump_telemetry(Telemetry_XInputCalls);
    const int32_t mapped = sf::remap_xinput_user_index(dwUserIndex, state().cfg.assignedXInputSlot);
    if (mapped < 0) return ERROR_DEVICE_NOT_CONNECTED;
    return fn(static_cast<DWORD>(mapped), pState);
}

template <size_t Idx>
DWORD WINAPI Detour_XInputSetState(DWORD dwUserIndex, XINPUT_VIBRATION* pVib) {
    auto fn = g_xi[Idx].origSetState;
    if (!fn) return ERROR_DEVICE_NOT_CONNECTED;
    if (!is_active() || !has_flag(sf::HookFlag_XInputIsolation)) {
        return fn(dwUserIndex, pVib);
    }
    const int32_t mapped = sf::remap_xinput_user_index(dwUserIndex, state().cfg.assignedXInputSlot);
    if (mapped < 0) return ERROR_DEVICE_NOT_CONNECTED;
    return fn(static_cast<DWORD>(mapped), pVib);
}

template <size_t Idx>
DWORD WINAPI Detour_XInputGetCapabilities(DWORD dwUserIndex, DWORD dwFlags, XINPUT_CAPABILITIES* pCaps) {
    auto fn = g_xi[Idx].origGetCaps;
    if (!fn) return ERROR_DEVICE_NOT_CONNECTED;
    if (!is_active() || !has_flag(sf::HookFlag_XInputIsolation)) {
        return fn(dwUserIndex, dwFlags, pCaps);
    }
    const int32_t mapped = sf::remap_xinput_user_index(dwUserIndex, state().cfg.assignedXInputSlot);
    if (mapped < 0) return ERROR_DEVICE_NOT_CONNECTED;
    return fn(static_cast<DWORD>(mapped), dwFlags, pCaps);
}

template <size_t Idx>
DWORD WINAPI Detour_XInputGetBatteryInformation(DWORD dwUserIndex, BYTE devType, XINPUT_BATTERY_INFORMATION* pBat) {
    auto fn = g_xi[Idx].origGetBattery;
    if (!fn) return ERROR_DEVICE_NOT_CONNECTED;
    if (!is_active() || !has_flag(sf::HookFlag_XInputIsolation)) {
        return fn(dwUserIndex, devType, pBat);
    }
    const int32_t mapped = sf::remap_xinput_user_index(dwUserIndex, state().cfg.assignedXInputSlot);
    if (mapped < 0) return ERROR_DEVICE_NOT_CONNECTED;
    return fn(static_cast<DWORD>(mapped), devType, pBat);
}

template <size_t Idx>
DWORD WINAPI Detour_XInputGetKeystroke(DWORD dwUserIndex, DWORD dwReserved, PXINPUT_KEYSTROKE pKey) {
    auto fn = g_xi[Idx].origGetKeystroke;
    if (!fn) return ERROR_DEVICE_NOT_CONNECTED;
    if (!is_active() || !has_flag(sf::HookFlag_XInputIsolation)) {
        return fn(dwUserIndex, dwReserved, pKey);
    }
    // XUSER_INDEX_ANY (0xFF), o uso mais comum em telas de "aperte qualquer botão", vira o controle deste
    // jogador; o índice virtual dele é sempre 0.
    const DWORD virtualIdx = (dwUserIndex == XUSER_INDEX_ANY) ? 0u : dwUserIndex;
    const int32_t mapped = sf::remap_xinput_user_index(virtualIdx, state().cfg.assignedXInputSlot);
    if (mapped < 0) return ERROR_DEVICE_NOT_CONNECTED;
    const DWORD rc = fn(static_cast<DWORD>(mapped), dwReserved, pKey);
    // A API preenche UserIndex com o slot físico (ex.: 2); o jogo tem que ver o índice que ele pediu.
    if (rc == ERROR_SUCCESS && pKey) pKey->UserIndex = static_cast<BYTE>(virtualIdx);
    return rc;
}

template <size_t Idx>
DWORD WINAPI Detour_XInputGetCapabilitiesEx(DWORD a1, DWORD dwUserIndex, DWORD dwFlags, void* pCapsEx) {
    auto fn = g_xi[Idx].origGetCapsEx;
    if (!fn) return ERROR_DEVICE_NOT_CONNECTED;
    if (!is_active() || !has_flag(sf::HookFlag_XInputIsolation)) {
        return fn(a1, dwUserIndex, dwFlags, pCapsEx);
    }
    const int32_t mapped = sf::remap_xinput_user_index(dwUserIndex, state().cfg.assignedXInputSlot);
    if (mapped < 0) return ERROR_DEVICE_NOT_CONNECTED;
    return fn(a1, static_cast<DWORD>(mapped), dwFlags, pCapsEx);
}

template <size_t Idx>
bool hook_xinput_slot(HMODULE mod, bool enableImmediately) {
    bool any = false;
    auto try_hook = [&](void* target, void* detour, void** orig) {
        if (!target) return;
        if (MH_CreateHook(target, detour, orig) == MH_OK) {
            if (enableImmediately) MH_EnableHook(target);
            any = true;
        }
    };

    try_hook(reinterpret_cast<void*>(GetProcAddress(mod, "XInputGetState")),
             reinterpret_cast<void*>(&Detour_XInputGetState<Idx>),
             reinterpret_cast<void**>(&g_xi[Idx].origGetState));
    try_hook(reinterpret_cast<void*>(GetProcAddress(mod, MAKEINTRESOURCEA(100))),
             reinterpret_cast<void*>(&Detour_XInputGetStateEx<Idx>),
             reinterpret_cast<void**>(&g_xi[Idx].origGetStateEx));
    try_hook(reinterpret_cast<void*>(GetProcAddress(mod, "XInputSetState")),
             reinterpret_cast<void*>(&Detour_XInputSetState<Idx>),
             reinterpret_cast<void**>(&g_xi[Idx].origSetState));
    try_hook(reinterpret_cast<void*>(GetProcAddress(mod, "XInputGetCapabilities")),
             reinterpret_cast<void*>(&Detour_XInputGetCapabilities<Idx>),
             reinterpret_cast<void**>(&g_xi[Idx].origGetCaps));
    try_hook(reinterpret_cast<void*>(GetProcAddress(mod, "XInputGetBatteryInformation")),
             reinterpret_cast<void*>(&Detour_XInputGetBatteryInformation<Idx>),
             reinterpret_cast<void**>(&g_xi[Idx].origGetBattery));
    try_hook(reinterpret_cast<void*>(GetProcAddress(mod, "XInputGetKeystroke")),
             reinterpret_cast<void*>(&Detour_XInputGetKeystroke<Idx>),
             reinterpret_cast<void**>(&g_xi[Idx].origGetKeystroke));
    try_hook(reinterpret_cast<void*>(GetProcAddress(mod, MAKEINTRESOURCEA(108))),
             reinterpret_cast<void*>(&Detour_XInputGetCapabilitiesEx<Idx>),
             reinterpret_cast<void**>(&g_xi[Idx].origGetCapsEx));

    return any;
}

bool attach_xinput_module(HMODULE mod, const wchar_t* tag, bool enableImmediately) {
    if (!mod || !g_xiLockInit) return false;
    EnterCriticalSection(&g_xiLock);

    size_t slotIdx = kMaxXInputMods;
    for (size_t i = 0; i < kMaxXInputMods; ++i) {
        if (g_xi[i].module == mod) {
            LeaveCriticalSection(&g_xiLock);
            return true;
        }
        if (g_xi[i].module == nullptr && slotIdx == kMaxXInputMods) slotIdx = i;
    }
    if (slotIdx >= kMaxXInputMods) {
        LeaveCriticalSection(&g_xiLock);
        return false;
    }

    g_xi[slotIdx].module = mod;
    bool ok = false;
    switch (slotIdx) {
        case 0: ok = hook_xinput_slot<0>(mod, enableImmediately); break;
        case 1: ok = hook_xinput_slot<1>(mod, enableImmediately); break;
        case 2: ok = hook_xinput_slot<2>(mod, enableImmediately); break;
        case 3: ok = hook_xinput_slot<3>(mod, enableImmediately); break;
    }
    if (!ok) g_xi[slotIdx].module = nullptr;
    LeaveCriticalSection(&g_xiLock);

    if (ok) {
        hook_log("Hooked XInput module %ls (slot %zu -> physical slot %d).",
                 tag, slotIdx, state().cfg.assignedXInputSlot);
        record_active_hook_flag(sf::HookFlag_XInputIsolation);
    }
    return ok;
}

// ============================================================================
// 2. BLOQUEIO DO WINRT Windows.Gaming.Input (combase!RoGetActivationFactory)
//    Força o Unity 2022 New Input System / Unreal / UWP a usar XInput + RawInput HID isolados
// ============================================================================
using RoGetActivationFactoryFn     = HRESULT(WINAPI*)(void*, REFIID, void**);
using WindowsGetStringRawBufferFn  = PCWSTR(WINAPI*)(void*, UINT32*);

RoGetActivationFactoryFn    g_origRoGetActivationFactory    = nullptr;
WindowsGetStringRawBufferFn g_fnWindowsGetStringRawBuffer   = nullptr;
std::atomic<int>            g_winrtLogCount{0};

HRESULT WINAPI Detour_RoGetActivationFactory(void* activatableClassId, REFIID iid, void** factory) {
    if (is_active() && has_flag(sf::HookFlag_BlockWinRtGamepad) && activatableClassId && g_fnWindowsGetStringRawBuffer) {
        UINT32 len = 0;
        PCWSTR raw = g_fnWindowsGetStringRawBuffer(activatableClassId, &len);
        if (raw && len >= 21) {
            const std::wstring lower = sf::to_lower_wide(std::wstring_view(raw, len));
            if (lower.rfind(L"windows.gaming.input.", 0) == 0) {
                if (factory) *factory = nullptr;
                if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->winrtBlockedCount);
                if (g_winrtLogCount.fetch_add(1) < 5) {
                    hook_log("Blocked WinRT %ls -> game will use isolated XInput/RawInput.", raw);
                }
                return CLASS_E_CLASSNOTAVAILABLE;
            }
        }
    }
    return g_origRoGetActivationFactory ? g_origRoGetActivationFactory(activatableClassId, iid, factory) : E_FAIL;
}

// ============================================================================
// 3. ISOLAMENTO DE HID NO RAWINPUT + RIDEV_INPUTSINK + BLOQUEIO DE HID NO CreateFileW
// ============================================================================
using GetRawInputDeviceListFn   = UINT(WINAPI*)(PRAWINPUTDEVICELIST, PUINT, UINT);
using GetRawInputDeviceInfoWFn  = UINT(WINAPI*)(HANDLE, UINT, LPVOID, PUINT);
using RegisterRawInputDevicesFn = BOOL(WINAPI*)(PCRAWINPUTDEVICE, UINT, UINT);
using GetRawInputDataFn         = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
using GetRawInputBufferFn       = UINT(WINAPI*)(PRAWINPUT, PUINT, UINT);
using CreateFileWFn             = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);

GetRawInputDeviceListFn   g_origGetRawInputDeviceList   = nullptr;
GetRawInputDeviceInfoWFn  g_origGetRawInputDeviceInfoW  = nullptr;
RegisterRawInputDevicesFn g_origRegisterRawInputDevices = nullptr;
GetRawInputDataFn         g_origGetRawInputData         = nullptr;
GetRawInputBufferFn       g_origGetRawInputBuffer       = nullptr;
CreateFileWFn             g_origCreateFileW             = nullptr;

// Configuração de HID do jogador (allowedHidPath / VID / PID / blockedHidPaths). Começa com a cópia do início
// (state().cfg) e é recarregada ao vivo da memória compartilhada quando o host muda o hidConfigSeq (controle
// reconectado). Instantâneo imutável trocado sob SRWLOCK: quem está no meio de uma chamada fica com o antigo.
struct HidConfigSnapshot {
    uint16_t                  vid = 0;
    uint16_t                  pid = 0;
    std::wstring              allowedLower;       // caminho HID normalizado do controle do jogador
    std::wstring              spoofedIg00Lower;   // mesmo caminho com &ig_00 (spoof do slot 0)
    std::vector<std::wstring> blockedLower;       // caminhos HID normalizados dos controles dos outros jogadores
};

SRWLOCK                                  g_hidCfgLock = SRWLOCK_INIT;
std::shared_ptr<const HidConfigSnapshot> g_hidCfg;
std::atomic<LONG>                        g_hidCfgSeenSeq{-1};  // último hidConfigSeq (par) aplicado
std::atomic<bool>                        g_hidCfgReloading{false};

// Cache de classificação por handle: 0 = não é gamepad (permitir), 1 = gamepad permitido, -1 = gamepad bloqueado.
// Invalida em hot-plug (época nova quando a lista de dispositivos muda ou chega WM_INPUT_DEVICE_CHANGE), expira em
// 10 s (o Windows pode reaproveitar o HANDLE de um controle desconectado) e usa substituição em anel quando enche.
logic::HandleClassCache<64> g_handleCache{};
std::atomic<uint32_t>       g_rawDeviceEpoch{1};
std::atomic<UINT>           g_lastRawDeviceCount{0};
constexpr ULONGLONG         kHandleCacheTtlMs = 10000;

std::wstring rewrite_ig_to_00(const std::wstring& lowerPath) {
    std::wstring out = lowerPath;
    const size_t pos = out.find(L"&ig_");
    if (pos != std::wstring::npos && pos + 6 <= out.size()) {
        out[pos + 4] = L'0';
        out[pos + 5] = L'0';
    }
    return out;
}

std::wstring normalize_hid_path_lower(std::wstring_view raw) {
    std::wstring out = sf::to_lower_wide(raw);
    while (!out.empty() && out.back() == L'\0') out.pop_back();
    // Normaliza os prefixos de caminho de dispositivo HID do Windows (\\.\hid#, \??\hid# -> \\?\hid#) para que caminhos alternativos nunca escapem do isolamento
    if (out.size() >= 4 &&
        ((out[0] == L'\\' && out[1] == L'\\' && out[2] == L'.' && out[3] == L'\\') ||
         (out[0] == L'\\' && out[1] == L'?' && out[2] == L'?' && out[3] == L'\\'))) {
        out[0] = L'\\';
        out[1] = L'\\';
        out[2] = L'?';
        out[3] = L'\\';
    }
    return out;
}

std::wstring hid_instance_prefix(std::wstring_view normPath) {
    const size_t guidPos = normPath.find(L"#{");
    if (guidPos != std::wstring_view::npos && guidPos > 8) {
        return std::wstring(normPath.substr(0, guidPos));
    }
    return {};
}

bool hid_paths_equal(const std::wstring& a, const std::wstring& b) {
    if (a.empty() || b.empty()) return false;
    if (a == b) return true;
    // Compara o ID da instância do dispositivo antes do #{GUID} quando os drivers expõem GUIDs de classe de interface alternativos para o mesmo controle físico
    const std::wstring pa = hid_instance_prefix(a);
    const std::wstring pb = hid_instance_prefix(b);
    return !pa.empty() && pa == pb;
}

std::shared_ptr<const HidConfigSnapshot> make_hid_snapshot(uint16_t vid, uint16_t pid, const wchar_t* allowedPath,
                                                           uint32_t blockedCount, const wchar_t (*blockedPaths)[sf::kMaxHidPathBuf]) {
    auto snap = std::make_shared<HidConfigSnapshot>();
    snap->vid = vid;
    snap->pid = pid;
    snap->allowedLower = normalize_hid_path_lower(std::wstring_view(allowedPath, wcsnlen(allowedPath, sf::kMaxHidPathBuf)));
    if (!snap->allowedLower.empty() && state().cfg.assignedXInputSlot > 0) {
        snap->spoofedIg00Lower = rewrite_ig_to_00(snap->allowedLower);
    }
    const uint32_t count = std::min<uint32_t>(blockedCount, static_cast<uint32_t>(sf::kMaxBlockedHids));
    for (uint32_t i = 0; i < count; ++i) {
        const size_t len = wcsnlen(blockedPaths[i], sf::kMaxHidPathBuf);
        if (len == 0) continue;
        snap->blockedLower.push_back(normalize_hid_path_lower(std::wstring_view(blockedPaths[i], len)));
    }
    return snap;
}

void publish_hid_snapshot(std::shared_ptr<const HidConfigSnapshot> snap) {
    AcquireSRWLockExclusive(&g_hidCfgLock);
    g_hidCfg.swap(snap);
    ReleaseSRWLockExclusive(&g_hidCfgLock);
    // snap (o antigo) é liberado aqui, fora do lock
}

// Recarrega allowedHidPath/VID/PID/blockedHidPaths da memória compartilhada quando o host muda o hidConfigSeq.
// Leitura consistente estilo seqlock: só aceita a cópia se o seq era par e não mudou durante a cópia.
void maybe_reload_hid_config() {
    HookConfig* sh = state().sharedCfg;
    if (!sh) return;
    const LONG seqNow = load_acquire(&sh->hidConfigSeq);
    if ((seqNow & 1) != 0 || seqNow == g_hidCfgSeenSeq.load(std::memory_order_acquire)) return;
    if (g_hidCfgReloading.exchange(true, std::memory_order_acq_rel)) return;  // outra thread já está recarregando

    // Cópia no heap (16 caminhos de 260 wchar = ~8 KB), fora de qualquer lock
    struct RawHidCfg {
        uint16_t vid, pid;
        uint32_t blockedCount;
        wchar_t  allowed[sf::kMaxHidPathBuf];
        wchar_t  blocked[sf::kMaxBlockedHids][sf::kMaxHidPathBuf];
    };
    auto raw = std::make_unique<RawHidCfg>();
    const LONG seqUsed = logic::seqlock_read(&sh->hidConfigSeq, 8, [&] {
        raw->vid          = sh->allowedVid;
        raw->pid          = sh->allowedPid;
        raw->blockedCount = sh->blockedHidCount;
        std::memcpy(raw->allowed, sh->allowedHidPath, sizeof(raw->allowed));
        std::memcpy(raw->blocked, sh->blockedHidPaths, sizeof(raw->blocked));
    });
    const bool ok = (seqUsed >= 0);
    if (ok) {
        raw->allowed[sf::kMaxHidPathBuf - 1] = L'\0';
        publish_hid_snapshot(make_hid_snapshot(raw->vid, raw->pid, raw->allowed, raw->blockedCount, raw->blocked));
        g_hidCfgSeenSeq.store(seqUsed, std::memory_order_release);
        // Classificações em cache (RawInput/WinMM) foram feitas com a lista antiga
        notify_raw_input_device_change();
        hook_log("HID config reloaded live (seq %ld): VID %04X PID %04X, %u blocked HID path(s).",
                 static_cast<long>(seqUsed), static_cast<unsigned>(raw->vid), static_cast<unsigned>(raw->pid),
                 static_cast<unsigned>(std::min<uint32_t>(raw->blockedCount, static_cast<uint32_t>(sf::kMaxBlockedHids))));
    }
    g_hidCfgReloading.store(false, std::memory_order_release);
}

// Instantâneo atual da configuração de HID (confere antes se o host publicou uma nova)
std::shared_ptr<const HidConfigSnapshot> hid_config() {
    maybe_reload_hid_config();
    AcquireSRWLockShared(&g_hidCfgLock);
    std::shared_ptr<const HidConfigSnapshot> snap = g_hidCfg;
    ReleaseSRWLockShared(&g_hidCfgLock);
    if (!snap) {
        static const HidConfigSnapshot kEmpty{};
        return std::shared_ptr<const HidConfigSnapshot>(std::shared_ptr<const HidConfigSnapshot>(), &kEmpty);
    }
    return snap;
}

bool path_matches_blocked_hid(const HidConfigSnapshot& hid, const std::wstring& rawLowerPath) {
    const std::wstring normPath = normalize_hid_path_lower(rawLowerPath);
    for (const std::wstring& blk : hid.blockedLower) {
        if (hid_paths_equal(normPath, blk)) return true;
    }
    return false;
}

int classify_raw_hid_handle(HANDLE hDevice) {
    if (!hDevice || !g_origGetRawInputDeviceInfoW) return 0;

    const auto hid = hid_config();  // pode subir a época do cache se o host mudou a configuração de HID
    const uint32_t epoch = g_rawDeviceEpoch.load(std::memory_order_acquire);
    {
        int cached = 0;
        EnterCriticalSection(&g_xiLock);
        const bool hit = g_handleCache.lookup(hDevice, epoch, GetTickCount64(), kHandleCacheTtlMs, cached);
        LeaveCriticalSection(&g_xiLock);
        if (hit) return cached;
    }

    int cls = 0;
    RID_DEVICE_INFO info{};
    info.cbSize = sizeof(info);
    UINT infoSz = sizeof(info);
    if (g_origGetRawInputDeviceInfoW(hDevice, RIDI_DEVICEINFO, &info, &infoSz) != static_cast<UINT>(-1) &&
        info.dwType == RIM_TYPEHID &&
        info.hid.usUsagePage == 0x01 &&
        (info.hid.usUsage == 0x04 || info.hid.usUsage == 0x05 || info.hid.usUsage == 0x08)) {
        // É um gamepad / joystick HID
        if (!sf::is_gamepad_input_slot(state().cfg.assignedXInputSlot)) {
            cls = -1;  // Jogador só de teclado e mouse bloqueia todos os gamepads
        } else {
            UINT chars = 0;
            std::wstring lowerPath;
            if (g_origGetRawInputDeviceInfoW(hDevice, RIDI_DEVICENAME, nullptr, &chars) == 0 && chars > 0) {
                lowerPath.resize(chars, L'\0');
                if (g_origGetRawInputDeviceInfoW(hDevice, RIDI_DEVICENAME, lowerPath.data(), &chars) != static_cast<UINT>(-1)) {
                    lowerPath = normalize_hid_path_lower(lowerPath);
                }
            }
            if (!lowerPath.empty()) {
                if (path_matches_blocked_hid(*hid, lowerPath)) {
                    cls = -1;
                } else if (!hid->allowedLower.empty()) {
                    cls = hid_paths_equal(lowerPath, hid->allowedLower) ? 1 : -1;
                } else {
                    cls = 1;
                }
            }
        }
    }

    EnterCriticalSection(&g_xiLock);
    g_handleCache.store(hDevice, cls, epoch, GetTickCount64());
    LeaveCriticalSection(&g_xiLock);
    return cls;
}

UINT WINAPI Detour_GetRawInputDeviceList(PRAWINPUTDEVICELIST pList, PUINT puiNumDevices, UINT cbSize) {
    if (!g_origGetRawInputDeviceList) return static_cast<UINT>(-1);
    const UINT rc = g_origGetRawInputDeviceList(pList, puiNumDevices, cbSize);
    if (!is_active() || !has_flag(sf::HookFlag_RawInputFilter) || rc == static_cast<UINT>(-1) || pList == nullptr) {
        return rc;
    }
    // Lista com outro tamanho = controle conectado/desconectado -> nova época do cache de classificação
    if (g_lastRawDeviceCount.exchange(rc) != rc) {
        notify_raw_input_device_change();
    }

    UINT writeIdx = 0;
    for (UINT i = 0; i < rc; ++i) {
        if (pList[i].dwType == RIM_TYPEHID && classify_raw_hid_handle(pList[i].hDevice) == -1) {
            bump_telemetry(Telemetry_RawInputDropped);
            continue;
        }
        pList[writeIdx++] = pList[i];
    }
    if (puiNumDevices) *puiNumDevices = writeIdx;
    return writeIdx;
}

UINT WINAPI Detour_GetRawInputDeviceInfoW(HANDLE hDevice, UINT uiCommand, LPVOID pData, PUINT pcbSize) {
    if (!g_origGetRawInputDeviceInfoW) return static_cast<UINT>(-1);
    const UINT rc = g_origGetRawInputDeviceInfoW(hDevice, uiCommand, pData, pcbSize);
    if (!is_active() || !has_flag(sf::HookFlag_RawInputFilter) || rc == static_cast<UINT>(-1)) {
        return rc;
    }

    // Reescreve &IG_01..&IG_03 -> &IG_00 no gamepad permitido deste jogador para que o Unity/Rewired o associe ao índice 0 do XInput
    if (uiCommand == RIDI_DEVICENAME && pData != nullptr && state().cfg.assignedXInputSlot > 0 &&
        classify_raw_hid_handle(hDevice) == 1) {
        auto* wstr = reinterpret_cast<wchar_t*>(pData);
        const size_t len = wcslen(wstr);
        for (size_t i = 0; i + 5 < len; ++i) {
            if (wstr[i] == L'&' &&
                (wstr[i + 1] == L'I' || wstr[i + 1] == L'i') &&
                (wstr[i + 2] == L'G' || wstr[i + 2] == L'g') &&
                wstr[i + 3] == L'_') {
                wstr[i + 4] = L'0';
                wstr[i + 5] = L'0';
                break;
            }
        }
    }
    return rc;
}

BOOL WINAPI Detour_RegisterRawInputDevices(PCRAWINPUTDEVICE pRawInputDevices, UINT uiNumDevices, UINT cbSize) {
    if (!g_origRegisterRawInputDevices) return FALSE;
    if (!is_active() || !has_flag(sf::HookFlag_RawInputFilter) || !pRawInputDevices || uiNumDevices == 0 || uiNumDevices > 64) {
        return g_origRegisterRawInputDevices(pRawInputDevices, uiNumDevices, cbSize);
    }

    std::vector<RAWINPUTDEVICE> copy(pRawInputDevices, pRawInputDevices + uiNumDevices);
    const HWND ownHwnd = state().mainHwnd.load(std::memory_order_acquire);

    for (auto& d : copy) {
        if (d.usUsagePage == 0x01 && (d.usUsage == 0x04 || d.usUsage == 0x05 || d.usUsage == 0x08)) {
            if ((d.dwFlags & RIDEV_REMOVE) == 0) {
                HWND target = d.hwndTarget ? d.hwndTarget : ownHwnd;
                if (target && IsWindow(target)) {
                    d.hwndTarget = target;
                    d.dwFlags   |= RIDEV_INPUTSINK;  // Entrega os relatórios de gamepad do RawInput mesmo sem foco!
                }
            }
        }
    }
    return g_origRegisterRawInputDevices(copy.data(), uiNumDevices, cbSize);
}

UINT WINAPI Detour_GetRawInputData(HRAWINPUT hRawInput, UINT uiCommand, LPVOID pData, PUINT pcbSize, UINT cbSizeHeader) {
    if (!g_origGetRawInputData) return static_cast<UINT>(-1);
    const UINT capacity = pcbSize ? *pcbSize : 0;  // tamanho real do buffer do jogo
    const UINT res = g_origGetRawInputData(hRawInput, uiCommand, pData, pcbSize, cbSizeHeader);
    if (!is_active() || res == static_cast<UINT>(-1) || !pData || uiCommand != RID_INPUT ||
        res < offsetof(RAWINPUT, data)) {
        return res;
    }

    // Só os bytes de fato copiados (res) são do evento: nunca zera além disso
    // (evento de teclado no x64 tem 40 bytes, menos que sizeof(RAWINPUT); HID pode ser ainda menor)
    const size_t avail = (capacity != 0 && capacity < res) ? capacity : res;
    auto* raw = reinterpret_cast<RAWINPUT*>(pData);
    if (has_flag(sf::HookFlag_RawInputFilter) && raw->header.dwType == RIM_TYPEHID) {
        if (classify_raw_hid_handle(raw->header.hDevice) == -1) {
            logic::zero_raw_input_payload(raw, avail);
            bump_telemetry(Telemetry_RawInputDropped);
            return 0;
        }
    }
    if (has_flag(sf::HookFlag_BlockKbmInput) && sf::is_gamepad_input_slot(state().cfg.assignedXInputSlot)) {
        if ((raw->header.dwType == RIM_TYPEKEYBOARD || raw->header.dwType == RIM_TYPEMOUSE) && should_block_kbm_now(false)) {
            logic::zero_raw_input_payload(raw, avail);
            return 0;
        }
    }
    return res;
}

UINT WINAPI Detour_GetRawInputBuffer(PRAWINPUT pData, PUINT pcbSize, UINT cbSizeHeader) {
    if (!g_origGetRawInputBuffer) return static_cast<UINT>(-1);
    const UINT capacity = pcbSize ? *pcbSize : 0;  // tamanho do buffer do jogo, lido ANTES da chamada
    const UINT count = g_origGetRawInputBuffer(pData, pcbSize, cbSizeHeader);
    if (!is_active() || count == 0 || count == static_cast<UINT>(-1) || !pData || capacity == 0) {
        return count;
    }

    // Marca e zera SÓ o payload (header.dwSize) das entradas bloqueadas, sem passar do fim do buffer
    // e sem tocar no header do evento seguinte (enquadramento NEXTRAWINPUTBLOCK preservado)
    const bool filterHid = has_flag(sf::HookFlag_RawInputFilter);
    const bool filterKbm = has_flag(sf::HookFlag_BlockKbmInput) && sf::is_gamepad_input_slot(state().cfg.assignedXInputSlot);
    logic::filter_raw_input_buffer(pData, count, capacity, [&](const RAWINPUT& ev) -> bool {
        if (ev.header.dwType == RIM_TYPEHID) {
            if (filterHid && classify_raw_hid_handle(ev.header.hDevice) == -1) {
                bump_telemetry(Telemetry_RawInputDropped);
                return true;
            }
            return false;
        }
        if (filterKbm && (ev.header.dwType == RIM_TYPEKEYBOARD || ev.header.dwType == RIM_TYPEMOUSE)) {
            return should_block_kbm_now(false);
        }
        return false;
    });
    return count;
}

HANDLE WINAPI Detour_CreateFileW(LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
                                 LPSECURITY_ATTRIBUTES lpSec, DWORD dwDisp, DWORD dwFlags, HANDLE hTemplate) {
    if (is_active() && has_flag(sf::HookFlag_RawInputFilter) && lpFileName &&
        lpFileName[0] == L'\\' &&
        ((lpFileName[1] == L'\\' && (lpFileName[2] == L'?' || lpFileName[2] == L'.')) ||
         (lpFileName[1] == L'?' && lpFileName[2] == L'?')) &&
        lpFileName[3] == L'\\' &&
        (lpFileName[4] == L'h' || lpFileName[4] == L'H') &&
        (lpFileName[5] == L'i' || lpFileName[5] == L'I') &&
        (lpFileName[6] == L'd' || lpFileName[6] == L'D') &&
        lpFileName[7] == L'#') {
        const std::wstring lower = normalize_hid_path_lower(lpFileName);
        const auto hid = hid_config();
        if (path_matches_blocked_hid(*hid, lower)) {
            bump_telemetry(Telemetry_RawInputDropped);
            SetLastError(ERROR_ACCESS_DENIED);
            return INVALID_HANDLE_VALUE;
        }
        // Desfaz o spoof do IG_00 de volta ao caminho HID real do jogador se a engine tentar abrir o nome falsificado
        if (!hid->spoofedIg00Lower.empty() && !hid->allowedLower.empty() &&
            hid_paths_equal(lower, hid->spoofedIg00Lower) && !hid_paths_equal(lower, hid->allowedLower)) {
            return g_origCreateFileW(hid->allowedLower.c_str(), dwDesiredAccess, dwShareMode, lpSec, dwDisp, dwFlags, hTemplate);
        }
    }
    return g_origCreateFileW ? g_origCreateFileW(lpFileName, dwDesiredAccess, dwShareMode, lpSec, dwDisp, dwFlags, hTemplate)
                             : INVALID_HANDLE_VALUE;
}

// ============================================================================
// 4. ISOLAMENTO DO DIRECTINPUT 8 e 7 (dinput8!DirectInput8Create, dinput!DirectInputCreateA/W/Ex
//    -> EnumDevices + CreateDevice(Ex) + SetCooperativeLevel)
// ============================================================================
// Cada combinação (DirectInput 8 ANSI/Unicode, DirectInput 7 ANSI/Unicode e os dispositivos de cada um) tem uma
// vtable com funções próprias. O original de cada função interceptada fica numa tabela pelo endereço dela, e o
// desvio acha o seu pelo vtable[idx] do objeto (o MinHook altera a função, não a vtable). Antes só a vtable do
// PRIMEIRO objeto era interceptada: com o overlay da Steam criando um DirectInput8 Unicode antes, o jogo ANSI
// ficava sem filtro e todos os controles apareciam para todos os jogadores.
struct MinimalDiDeviceInstanceHeader {  // começo comum do DIDEVICEINSTANCEA/W (DirectInput 3 a 8)
    DWORD dwSize;
    GUID  guidInstance;
    GUID  guidProduct;
    DWORD dwDevType;
};

using DiEnumCallbackFn     = BOOL(CALLBACK*)(const MinimalDiDeviceInstanceHeader*, LPVOID);
using DiCreateDeviceFn     = HRESULT(STDMETHODCALLTYPE*)(void*, REFGUID, void**, LPUNKNOWN);
using Di7CreateDeviceExFn  = HRESULT(STDMETHODCALLTYPE*)(void*, REFGUID, REFIID, void**, LPUNKNOWN);
using DiEnumDevicesFn      = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, DiEnumCallbackFn, LPVOID, DWORD);
using DiDevSetCoopLevelFn  = HRESULT(STDMETHODCALLTYPE*)(void*, HWND, DWORD);
using DirectInput8CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
using DirectInputCreateFn  = HRESULT(WINAPI*)(HINSTANCE, DWORD, LPVOID*, LPUNKNOWN);
using DirectInputCreateExFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);

// Índices de vtable: IDirectInput(8)::CreateDevice = [3], EnumDevices = [4], IDirectInput7::CreateDeviceEx = [9],
// IDirectInputDevice(8)::GetCapabilities = [3], GetProperty = [5], SetCooperativeLevel = [13]
constexpr int kDiCreateDevice   = 3;
constexpr int kDiEnumDevices    = 4;
constexpr int kDi7CreateDeviceEx = 9;
constexpr int kDiDevSetCoop     = 13;

DirectInput8CreateFn  g_origDirectInput8Create  = nullptr;
DirectInputCreateFn   g_origDirectInputCreateA  = nullptr;
DirectInputCreateFn   g_origDirectInputCreateW  = nullptr;
DirectInputCreateExFn g_origDirectInputCreateEx = nullptr;
std::atomic<bool>     g_di8Hooked{false};
std::atomic<bool>     g_di7Hooked{false};

struct DiOrigSlot {
    void* target = nullptr;
    void* orig   = nullptr;
};
constexpr int    kMaxDiSlots = 48;
DiOrigSlot       g_diSlots[kMaxDiSlots];
std::atomic<int> g_diSlotCount{0};
SRWLOCK          g_diSlotLock = SRWLOCK_INIT;

void* di_vtbl_entry(void* obj, int idx) {
    if (!obj) return nullptr;
    void** vt = *reinterpret_cast<void***>(obj);
    return vt ? vt[idx] : nullptr;
}

// Original da função na posição idx da vtable deste objeto (nullptr se não foi interceptada)
void* di_orig_of(void* self, int idx) {
    void* target = di_vtbl_entry(self, idx);
    const int n = g_diSlotCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) {
        if (g_diSlots[i].target == target) return g_diSlots[i].orig;
    }
    return nullptr;
}

// Intercepta a função vtable[idx] do objeto, uma vez por endereço. true = hook novo instalado agora.
bool di_hook_slot(void* obj, int idx, void* detour) {
    void* target = di_vtbl_entry(obj, idx);
    if (!target) return false;
    AcquireSRWLockExclusive(&g_diSlotLock);
    const int n = g_diSlotCount.load(std::memory_order_relaxed);
    bool known = false;
    for (int i = 0; i < n; ++i) {
        if (g_diSlots[i].target == target) known = true;
    }
    void* orig = nullptr;
    const bool ok = !known && n < kMaxDiSlots && MH_CreateHook(target, detour, &orig) == MH_OK;
    if (ok) {
        g_diSlots[n].target = target;
        g_diSlots[n].orig   = orig;
        g_diSlotCount.store(n + 1, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_diSlotLock);
    if (ok) MH_EnableHook(target);
    return ok;
}

struct DiEnumWrapCtx {
    DiEnumCallbackFn userCb  = nullptr;
    LPVOID           userRef = nullptr;
};

BOOL CALLBACK Detour_DiEnumFilterCb(const MinimalDiDeviceInstanceHeader* inst, LPVOID pvRef) {
    auto* ctx = reinterpret_cast<DiEnumWrapCtx*>(pvRef);
    if (!ctx || !ctx->userCb || !inst) return 0;

    // Controle de jogo: DI8DEVTYPE_JOYSTICK(0x14)..SUPPLEMENTAL(0x1C) ou DIDEVTYPE_JOYSTICK(4) do DirectInput 7
    if (logic::di_is_game_controller(inst->dwDevType) && is_active() && has_flag(sf::HookFlag_DirectInputFilter)) {
        if (!sf::is_gamepad_input_slot(state().cfg.assignedXInputSlot)) {
            if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->dinputFilteredCount);
            return 1;  // DIENUM_CONTINUE (esconde o gamepad do jogador só de teclado e mouse)
        }
        const uint16_t vid = LOWORD(inst->guidProduct.Data1);
        const uint16_t pid = HIWORD(inst->guidProduct.Data1);
        const auto hid = hid_config();
        if (hid->vid != 0 && (vid != hid->vid || pid != hid->pid)) {
            if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->dinputFilteredCount);
            return 1;  // Pula o controle de outro jogador
        }
    }
    return ctx->userCb(inst, ctx->userRef);
}

// DIDEVCAPS do dinput.h (11 DWORDs); só o dwDevType interessa aqui
struct MinimalDiDevCaps {
    DWORD dwSize;
    DWORD dwFlags;
    DWORD dwDevType;
    DWORD rest[8];
};
using DiDevGetCapsFn = HRESULT(STDMETHODCALLTYPE*)(void*, MinimalDiDevCaps*);

// Verdadeiro para teclado e mouse (DI8DEVTYPE 0x12/0x13 ou DIDEVTYPE 2/3 do DirectInput 7)
bool di_device_is_kbm(void* self) {
    auto getCaps = reinterpret_cast<DiDevGetCapsFn>(di_vtbl_entry(self, 3));
    if (!getCaps) return false;
    MinimalDiDevCaps caps{};
    caps.dwSize = sizeof(caps);
    if (FAILED(getCaps(self, &caps))) return false;
    return logic::di_is_keyboard_or_mouse(caps.dwDevType);
}

HRESULT STDMETHODCALLTYPE Detour_DiDevSetCoopLevel(void* self, HWND hwnd, DWORD dwFlags) {
    // Todos os dispositivos de uma interface dividem a mesma vtable, então este hook pega também teclado e mouse.
    // Pôr o teclado em segundo plano na cópia de um jogador de controle fazia ela receber as teclas do
    // jogador de teclado (o P1 apertava W e o P2 andava junto). Teclado/mouse só vão para segundo plano na
    // cópia do próprio jogador de teclado e mouse.
    const bool shouldBackground =
        is_active() && has_flag(sf::HookFlag_DirectInputFilter) &&
        (!sf::is_gamepad_input_slot(state().cfg.assignedXInputSlot) || !di_device_is_kbm(self));
    if (shouldBackground) {
        // DISCL_EXCLUSIVE(0x1) | DISCL_NONEXCLUSIVE(0x2) | DISCL_FOREGROUND(0x4) | DISCL_BACKGROUND(0x8)
        if (dwFlags & 0x04) {
            dwFlags = (dwFlags & ~0x05u) | 0x0Au;  // Troca para DISCL_BACKGROUND | DISCL_NONEXCLUSIVE
        }
    }
    auto orig = reinterpret_cast<DiDevSetCoopLevelFn>(di_orig_of(self, kDiDevSetCoop));
    return orig ? orig(self, hwnd, dwFlags) : E_FAIL;
}

// Conferido com o dinput.h do Windows SDK do MinGW (DIPROPHEADER, DIPROPGUIDANDPATH, DIPROP_GUIDANDPATH=12, DIPH_DEVICE=0)
struct MinimalDiPropHeader {
    DWORD dwSize;
    DWORD dwHeaderSize;
    DWORD dwObj;
    DWORD dwHow;
};

struct MinimalDiPropGuidAndPath {
    MinimalDiPropHeader diph;
    GUID                guidClass;
    WCHAR               wszPath[MAX_PATH];
};

using DiDevReleaseFn     = ULONG(STDMETHODCALLTYPE*)(void*);
using DiDevGetPropertyFn = HRESULT(STDMETHODCALLTYPE*)(void*, const GUID*, MinimalDiPropHeader*);

// Depois de criar um dispositivo (DirectInput 7 ou 8, ANSI ou Unicode): recusa o controle físico de outro jogador e
// intercepta o SetCooperativeLevel da vtable desse tipo de dispositivo
HRESULT after_di_device_created(HRESULT hr, void** ppDev) {
    if (FAILED(hr) || !ppDev || !*ppDev) return hr;
    // Caminho HID físico (GetProperty(DIPROP_GUIDANDPATH)): isola DOIS controles IDÊNTICOS (mesmo VID e PID,
    // ex.: dois DualSense / dois Xbox Series / dois 8BitDo)
    auto getPropFn = reinterpret_cast<DiDevGetPropertyFn>(di_vtbl_entry(*ppDev, 5));
    auto relFn     = reinterpret_cast<DiDevReleaseFn>(di_vtbl_entry(*ppDev, 2));
    if (is_active() && has_flag(sf::HookFlag_DirectInputFilter) && getPropFn && relFn) {
        MinimalDiPropGuidAndPath prop{};
        prop.diph.dwSize       = sizeof(prop);
        prop.diph.dwHeaderSize = sizeof(prop.diph);
        prop.diph.dwObj        = 0;
        prop.diph.dwHow        = 0;  // DIPH_DEVICE
        const GUID* kDipropGuidAndPath = reinterpret_cast<const GUID*>(static_cast<uintptr_t>(12));
        if (SUCCEEDED(getPropFn(*ppDev, kDipropGuidAndPath, &prop.diph)) && prop.wszPath[0] != L'\0') {
            const std::wstring normPath = normalize_hid_path_lower(prop.wszPath);
            if (path_matches_blocked_hid(*hid_config(), normPath)) {
                relFn(*ppDev);
                *ppDev = nullptr;
                if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->dinputFilteredCount);
                return static_cast<HRESULT>(0x80040154L);  // DIERR_DEVICENOTREG
            }
        }
    }
    if (di_hook_slot(*ppDev, kDiDevSetCoop, reinterpret_cast<void*>(&Detour_DiDevSetCoopLevel))) {
        hook_log("Hooked IDirectInputDevice::SetCooperativeLevel -> background input enabled.");
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Detour_DiCreateDevice(void* self, REFGUID rguid, void** ppDev, LPUNKNOWN pUnk) {
    auto orig = reinterpret_cast<DiCreateDeviceFn>(di_orig_of(self, kDiCreateDevice));
    const HRESULT hr = orig ? orig(self, rguid, ppDev, pUnk) : E_FAIL;
    return after_di_device_created(hr, ppDev);
}

HRESULT STDMETHODCALLTYPE Detour_Di7CreateDeviceEx(void* self, REFGUID rguid, REFIID riid, void** ppDev, LPUNKNOWN pUnk) {
    auto orig = reinterpret_cast<Di7CreateDeviceExFn>(di_orig_of(self, kDi7CreateDeviceEx));
    const HRESULT hr = orig ? orig(self, rguid, riid, ppDev, pUnk) : E_FAIL;
    return after_di_device_created(hr, ppDev);
}

HRESULT STDMETHODCALLTYPE Detour_DiEnumDevices(void* self, DWORD dwDevType, DiEnumCallbackFn lpCb, LPVOID pvRef, DWORD dwFlags) {
    auto orig = reinterpret_cast<DiEnumDevicesFn>(di_orig_of(self, kDiEnumDevices));
    if (!orig) return E_FAIL;
    if (!is_active() || !has_flag(sf::HookFlag_DirectInputFilter) || !lpCb) {
        return orig(self, dwDevType, lpCb, pvRef, dwFlags);
    }
    DiEnumWrapCtx ctx{lpCb, pvRef};
    return orig(self, dwDevType, &Detour_DiEnumFilterCb, &ctx, dwFlags);
}

// Intercepta CreateDevice/EnumDevices (e CreateDeviceEx do DirectInput 7) da interface recém-criada
void hook_di_interface(void* di, const char* label, bool hasCreateDeviceEx) {
    if (!di) return;
    bool fresh = di_hook_slot(di, kDiEnumDevices, reinterpret_cast<void*>(&Detour_DiEnumDevices));
    fresh |= di_hook_slot(di, kDiCreateDevice, reinterpret_cast<void*>(&Detour_DiCreateDevice));
    if (hasCreateDeviceEx) fresh |= di_hook_slot(di, kDi7CreateDeviceEx, reinterpret_cast<void*>(&Detour_Di7CreateDeviceEx));
    if (fresh) {
        record_active_hook_flag(sf::HookFlag_DirectInputFilter);
        hook_log("DirectInput vtable hooked (%s): EnumDevices & CreateDevice.", label);
    }
}

constexpr GUID kIID_IDirectInput8A = {0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
constexpr GUID kIID_IDirectInput7A = {0x9A4CB684, 0x236D, 0x11D3, {0x8E, 0x9D, 0x00, 0xC0, 0x4F, 0x68, 0x44, 0xAE}};
constexpr GUID kIID_IDirectInput7W = {0x9A4CB685, 0x236D, 0x11D3, {0x8E, 0x9D, 0x00, 0xC0, 0x4F, 0x68, 0x44, 0xAE}};

HRESULT WINAPI Detour_DirectInput8Create(HINSTANCE hinst, DWORD dwVer, REFIID riid, LPVOID* ppvOut, LPUNKNOWN punkOuter) {
    const HRESULT hr = g_origDirectInput8Create ? g_origDirectInput8Create(hinst, dwVer, riid, ppvOut, punkOuter) : E_FAIL;
    if (SUCCEEDED(hr) && ppvOut && *ppvOut) {
        hook_di_interface(*ppvOut, IsEqualGUID(riid, kIID_IDirectInput8A) ? "DI8 A" : "DI8 W", false);
    }
    return hr;
}

HRESULT WINAPI Detour_DirectInputCreateA(HINSTANCE hinst, DWORD dwVer, LPVOID* ppv, LPUNKNOWN punkOuter) {
    const HRESULT hr = g_origDirectInputCreateA ? g_origDirectInputCreateA(hinst, dwVer, ppv, punkOuter) : E_FAIL;
    if (SUCCEEDED(hr) && ppv && *ppv) hook_di_interface(*ppv, "DI7 A", false);
    return hr;
}

HRESULT WINAPI Detour_DirectInputCreateW(HINSTANCE hinst, DWORD dwVer, LPVOID* ppv, LPUNKNOWN punkOuter) {
    const HRESULT hr = g_origDirectInputCreateW ? g_origDirectInputCreateW(hinst, dwVer, ppv, punkOuter) : E_FAIL;
    if (SUCCEEDED(hr) && ppv && *ppv) hook_di_interface(*ppv, "DI7 W", false);
    return hr;
}

HRESULT WINAPI Detour_DirectInputCreateEx(HINSTANCE hinst, DWORD dwVer, REFIID riid, LPVOID* ppv, LPUNKNOWN punkOuter) {
    const HRESULT hr = g_origDirectInputCreateEx ? g_origDirectInputCreateEx(hinst, dwVer, riid, ppv, punkOuter) : E_FAIL;
    if (SUCCEEDED(hr) && ppv && *ppv) {
        // Só a IDirectInput7 tem CreateDeviceEx; as interfaces 1/2 param no índice 8
        const bool is7A = IsEqualGUID(riid, kIID_IDirectInput7A);
        const bool is7W = IsEqualGUID(riid, kIID_IDirectInput7W);
        hook_di_interface(*ppv, is7A ? "DI7 A" : (is7W ? "DI7 W" : "DI7 Ex"), is7A || is7W);
    }
    return hr;
}

void attach_dinput8_module(HMODULE mod, bool enableImmediately) {
    if (!mod || g_di8Hooked.exchange(true)) return;
    void* addr = reinterpret_cast<void*>(GetProcAddress(mod, "DirectInput8Create"));
    if (addr && MH_CreateHook(addr, reinterpret_cast<void*>(&Detour_DirectInput8Create),
                              reinterpret_cast<void**>(&g_origDirectInput8Create)) == MH_OK) {
        if (enableImmediately) MH_EnableHook(addr);
        hook_log("Hooked dinput8!DirectInput8Create.");
    } else {
        g_di8Hooked.store(false);
    }
}

// DirectInput 7 e anteriores (dinput.dll): jogos de ~1998 a ~2004
void attach_dinput_legacy_module(HMODULE mod, bool enableImmediately) {
    if (!mod || g_di7Hooked.exchange(true)) return;
    bool any = false;
    auto try_hook = [&](const char* name, void* detour, void** orig) {
        if (void* addr = reinterpret_cast<void*>(GetProcAddress(mod, name))) {
            if (MH_CreateHook(addr, detour, orig) == MH_OK) {
                if (enableImmediately) MH_EnableHook(addr);
                any = true;
            }
        }
    };
    try_hook("DirectInputCreateA",  reinterpret_cast<void*>(&Detour_DirectInputCreateA),  reinterpret_cast<void**>(&g_origDirectInputCreateA));
    try_hook("DirectInputCreateW",  reinterpret_cast<void*>(&Detour_DirectInputCreateW),  reinterpret_cast<void**>(&g_origDirectInputCreateW));
    try_hook("DirectInputCreateEx", reinterpret_cast<void*>(&Detour_DirectInputCreateEx), reinterpret_cast<void**>(&g_origDirectInputCreateEx));
    if (any) {
        hook_log("Hooked dinput!DirectInputCreateA/W/Ex (DirectInput 7 and older).");
    } else {
        g_di7Hooked.store(false);
    }
}

// ============================================================================
// 4B. ISOLAMENTO DE JOYSTICK LEGADO DO WINMM (winmm!joyGetNumDevs/joyGetPos/joyGetPosEx/joyGetDevCaps)
// ============================================================================
using JoyGetNumDevsFn   = UINT(WINAPI*)();
using JoyGetPosFn       = MMRESULT(WINAPI*)(UINT, LPJOYINFO);
using JoyGetPosExFn     = MMRESULT(WINAPI*)(UINT, LPJOYINFOEX);
using JoyGetDevCapsWFn  = MMRESULT(WINAPI*)(UINT_PTR, LPJOYCAPSW, UINT);
using JoyGetDevCapsAFn  = MMRESULT(WINAPI*)(UINT_PTR, LPJOYCAPSA, UINT);

JoyGetNumDevsFn  g_origJoyGetNumDevs  = nullptr;
JoyGetPosFn      g_origJoyGetPos      = nullptr;
JoyGetPosExFn    g_origJoyGetPosEx    = nullptr;
JoyGetDevCapsWFn g_origJoyGetDevCapsW = nullptr;
JoyGetDevCapsAFn g_origJoyGetDevCapsA = nullptr;
std::atomic<bool> g_winmmHooked{false};

// O joyID do winmm NÃO segue a numeração dos slots de XInput: o joyID físico do jogador é descoberto casando o
// VID/PID do joyGetDevCaps (wMid/wPid) com allowedVid/allowedPid. Fica em cache e é refeito em hot-plug.
std::atomic<int>       g_joyPhysicalId{-1};
std::atomic<ULONGLONG> g_joyResolveMs{0};
std::atomic<bool>      g_joyResolvedOnce{false};
logic::JoyRescanThrottle g_joyRescan;  // controle desligado: nova varredura no máximo 1x/s (era a cada leitura)

int resolve_player_joy_id(bool force) {
    const ULONGLONG now = GetTickCount64();
    if (!force && g_joyResolvedOnce.load(std::memory_order_acquire) &&
        now - g_joyResolveMs.load(std::memory_order_relaxed) < 2000) {
        return g_joyPhysicalId.load(std::memory_order_acquire);
    }
    const auto& cfg = state().cfg;
    const auto hid = hid_config();
    int id = -1;
    if (!sf::is_gamepad_input_slot(cfg.assignedXInputSlot)) {
        id = -1;  // Jogador só de teclado e mouse: nenhum joystick
    } else if (hid->vid != 0 && g_origJoyGetNumDevs && g_origJoyGetDevCapsW) {
        const int ordinal = logic::same_model_hid_ordinal(hid->allowedLower, hid->blockedLower, hid->vid, hid->pid);
        id = logic::select_winmm_joy_id(g_origJoyGetNumDevs(), hid->vid, hid->pid,
                                        [](UINT joyId, logic::JoyProbeResult& r) {
            JOYCAPSW caps{};
            if (g_origJoyGetDevCapsW(joyId, &caps, sizeof(caps)) != JOYERR_NOERROR) return;
            r.capsOk = true;
            r.vid    = caps.wMid;
            r.pid    = caps.wPid;
            if (g_origJoyGetPosEx) {
                JOYINFOEX ji{};
                ji.dwSize  = sizeof(ji);
                ji.dwFlags = JOY_RETURNALL;
                r.connected = (g_origJoyGetPosEx(joyId, &ji) == JOYERR_NOERROR);
            }
        }, ordinal);
    } else if (cfg.assignedXInputSlot >= 0 && cfg.assignedXInputSlot <= 3) {
        // Sem VID/PID conhecido: melhor palpite antigo (joyID = slot XInput)
        id = cfg.assignedXInputSlot;
    }
    g_joyPhysicalId.store(id, std::memory_order_release);
    g_joyResolveMs.store(now, std::memory_order_relaxed);
    g_joyResolvedOnce.store(true, std::memory_order_release);
    return id;
}

UINT WINAPI Detour_joyGetNumDevs() {
    if (!g_origJoyGetNumDevs) return 0;
    if (!is_active() || !has_flag(sf::HookFlag_XInputIsolation)) {
        return g_origJoyGetNumDevs();
    }
    return sf::is_gamepad_input_slot(state().cfg.assignedXInputSlot) ? 1u : 0u;
}

MMRESULT WINAPI Detour_joyGetPos(UINT uJoyID, LPJOYINFO pji) {
    if (!g_origJoyGetPos) return JOYERR_UNPLUGGED;
    if (!is_active() || !has_flag(sf::HookFlag_XInputIsolation)) {
        return g_origJoyGetPos(uJoyID, pji);
    }
    const int phys = (uJoyID == 0) ? resolve_player_joy_id(false) : -1;
    if (phys < 0) {
        if (pji) std::memset(pji, 0, sizeof(JOYINFO));
        return JOYERR_UNPLUGGED;
    }
    MMRESULT rc = g_origJoyGetPos(static_cast<UINT>(phys), pji);
    if (rc == JOYERR_UNPLUGGED && g_joyRescan.allow(GetTickCount64())) {
        // Controle trocou de joyID (hot-plug): refaz o casamento por VID/PID uma vez
        const int again = resolve_player_joy_id(true);
        if (again >= 0 && again != phys) rc = g_origJoyGetPos(static_cast<UINT>(again), pji);
    }
    return rc;
}

MMRESULT WINAPI Detour_joyGetPosEx(UINT uJoyID, LPJOYINFOEX pji) {
    if (!g_origJoyGetPosEx) return JOYERR_UNPLUGGED;
    if (!is_active() || !has_flag(sf::HookFlag_XInputIsolation)) {
        return g_origJoyGetPosEx(uJoyID, pji);
    }
    const int phys = (uJoyID == 0) ? resolve_player_joy_id(false) : -1;
    if (phys < 0) {
        return JOYERR_UNPLUGGED;
    }
    MMRESULT rc = g_origJoyGetPosEx(static_cast<UINT>(phys), pji);
    if (rc == JOYERR_UNPLUGGED && g_joyRescan.allow(GetTickCount64())) {
        const int again = resolve_player_joy_id(true);
        if (again >= 0 && again != phys) rc = g_origJoyGetPosEx(static_cast<UINT>(again), pji);
    }
    return rc;
}

MMRESULT WINAPI Detour_joyGetDevCapsW(UINT_PTR uJoyID, LPJOYCAPSW pjc, UINT cbjc) {
    if (!g_origJoyGetDevCapsW) return JOYERR_PARMS;
    if (!is_active() || !has_flag(sf::HookFlag_XInputIsolation)) {
        return g_origJoyGetDevCapsW(uJoyID, pjc, cbjc);
    }
    const int phys = (uJoyID == 0) ? resolve_player_joy_id(false) : -1;
    if (phys < 0) return JOYERR_PARMS;
    return g_origJoyGetDevCapsW(static_cast<UINT_PTR>(phys), pjc, cbjc);
}

MMRESULT WINAPI Detour_joyGetDevCapsA(UINT_PTR uJoyID, LPJOYCAPSA pjc, UINT cbjc) {
    if (!g_origJoyGetDevCapsA) return JOYERR_PARMS;
    if (!is_active() || !has_flag(sf::HookFlag_XInputIsolation)) {
        return g_origJoyGetDevCapsA(uJoyID, pjc, cbjc);
    }
    const int phys = (uJoyID == 0) ? resolve_player_joy_id(false) : -1;
    if (phys < 0) return JOYERR_PARMS;
    return g_origJoyGetDevCapsA(static_cast<UINT_PTR>(phys), pjc, cbjc);
}

void attach_winmm_module(HMODULE mod, bool enableImmediately) {
    if (!mod || g_winmmHooked.exchange(true)) return;
    bool any = false;
    auto try_hook = [&](const char* name, void* detour, void** orig) {
        if (void* addr = reinterpret_cast<void*>(GetProcAddress(mod, name))) {
            if (MH_CreateHook(addr, detour, orig) == MH_OK) {
                if (enableImmediately) MH_EnableHook(addr);
                any = true;
            }
        }
    };
    try_hook("joyGetNumDevs",  reinterpret_cast<void*>(&Detour_joyGetNumDevs),  reinterpret_cast<void**>(&g_origJoyGetNumDevs));
    try_hook("joyGetPos",      reinterpret_cast<void*>(&Detour_joyGetPos),      reinterpret_cast<void**>(&g_origJoyGetPos));
    try_hook("joyGetPosEx",    reinterpret_cast<void*>(&Detour_joyGetPosEx),    reinterpret_cast<void**>(&g_origJoyGetPosEx));
    try_hook("joyGetDevCapsW", reinterpret_cast<void*>(&Detour_joyGetDevCapsW), reinterpret_cast<void**>(&g_origJoyGetDevCapsW));
    try_hook("joyGetDevCapsA", reinterpret_cast<void*>(&Detour_joyGetDevCapsA), reinterpret_cast<void**>(&g_origJoyGetDevCapsA));
    if (any) {
        hook_log("Hooked winmm.dll legacy joystick APIs (slot -> %d).", state().cfg.assignedXInputSlot);
    } else {
        g_winmmHooked.store(false);
    }
}

// ============================================================================
// 5. OBSERVADOR DE CARREGAMENTO DINÂMICO DE MÓDULOS (LoadLibraryExW)
// ============================================================================
using LoadLibraryExWFn = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);
LoadLibraryExWFn g_origLoadLibraryExW = nullptr;
TlsSlot          g_loadLibTls{};

std::atomic<bool> g_gameInputWarned{false};

bool is_xinput_module_attached(HMODULE mod) {
    if (!mod || !g_xiLockInit) return false;
    EnterCriticalSection(&g_xiLock);
    bool found = false;
    for (size_t i = 0; i < kMaxXInputMods; ++i) {
        if (g_xi[i].module == mod) {
            found = true;
            break;
        }
    }
    LeaveCriticalSection(&g_xiLock);
    return found;
}

// Depois de CADA carregamento com sucesso, confere por GetModuleHandleW os módulos de interesse que ainda não têm hook:
// pega também as dependências carregadas pelo próprio loader (dxgi.dll puxado pelo d3d11.dll, xinput puxado por um
// plugin, winmm puxado por uma engine), que nunca passam pelo nome pedido no LoadLibraryExW.
// (Não usa LdrRegisterDllNotification: o callback roda com o Loader Lock preso e o MinHook congela threads.)
void attach_pending_modules_after_load() {
    if (has_flag(sf::HookFlag_XInputIsolation)) {
        static const wchar_t* const kXiNames[] = {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll", L"xinputuap.dll"};
        for (const wchar_t* name : kXiNames) {
            HMODULE m = GetModuleHandleW(name);
            if (m && !is_xinput_module_attached(m)) attach_xinput_module(m, name, true);
        }
        if (!g_winmmHooked.load(std::memory_order_acquire)) {
            if (HMODULE m = GetModuleHandleW(L"winmm.dll")) attach_winmm_module(m, true);
        }
    }
    if (has_flag(sf::HookFlag_DirectInputFilter) && !g_di8Hooked.load(std::memory_order_acquire)) {
        if (HMODULE m = GetModuleHandleW(L"dinput8.dll")) attach_dinput8_module(m, true);
    }
    if (has_flag(sf::HookFlag_DirectInputFilter) && !g_di7Hooked.load(std::memory_order_acquire)) {
        if (HMODULE m = GetModuleHandleW(L"dinput.dll")) attach_dinput_legacy_module(m, true);
    }
    if (has_flag(sf::HookFlag_DxgiNoFullscreen) && !is_dxgi_exports_hooked()) {
        if (HMODULE m = GetModuleHandleW(L"dxgi.dll")) on_module_loaded_dxgi(m);
    }
    if (has_flag(sf::HookFlag_DxgiNoFullscreen) && !is_d3d9_exports_hooked()) {
        if (HMODULE m = GetModuleHandleW(L"d3d9.dll")) on_module_loaded_d3d9(m);
    }
    if (has_flag(sf::HookFlag_DxgiNoFullscreen) && !is_d3d8_exports_hooked()) {
        if (HMODULE m = GetModuleHandleW(L"d3d8.dll")) on_module_loaded_d3d8(m, true);
    }
    // GameInput (GameInput.dll / GameInputCreate) ainda NÃO é isolado: só registra no log para diagnóstico
    if (has_flag(sf::HookFlag_XInputIsolation) && !g_gameInputWarned.load(std::memory_order_relaxed)) {
        if (GetModuleHandleW(L"gameinput.dll") && !g_gameInputWarned.exchange(true)) {
            hook_log("WARNING: game loaded GameInput.dll; GameInput gamepads are NOT isolated per player (only XInput/RawInput/DirectInput/WinMM/WinRT are).");
        }
    }
}

HMODULE WINAPI Detour_LoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    HMODULE mod = g_origLoadLibraryExW ? g_origLoadLibraryExW(lpLibFileName, hFile, dwFlags) : nullptr;
    if (mod && is_active() &&
        (dwFlags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE | LOAD_LIBRARY_AS_IMAGE_RESOURCE)) == 0) {
        TlsReentryGuard guard(g_loadLibTls);
        if (guard.entered) {
            const DWORD savedErr = GetLastError();
            attach_pending_modules_after_load();
            SetLastError(savedErr);
        }
    }
    return mod;
}

}  // namespace

void notify_raw_input_device_change() {
    // Nova época: todas as classificações em cache ficam inválidas (handle reaproveitado / controle trocado)
    g_rawDeviceEpoch.fetch_add(1, std::memory_order_acq_rel);
    g_joyResolvedOnce.store(false, std::memory_order_release);
}

bool install_xinput_and_input_hooks() {
    g_loadLibTls.init();
    if (!g_xiLockInit) {
        InitializeCriticalSection(&g_xiLock);
        g_xiLockInit = true;
    }

    {
        const auto& cfg = state().cfg;
        publish_hid_snapshot(make_hid_snapshot(cfg.allowedVid, cfg.allowedPid, cfg.allowedHidPath,
                                               cfg.blockedHidCount, cfg.blockedHidPaths));
        // A cópia do início já corresponde ao hidConfigSeq atual (se estável); mudanças depois disso são recarregadas
        if (state().sharedCfg) {
            const LONG seq = load_acquire(&state().sharedCfg->hidConfigSeq);
            if ((seq & 1) == 0) g_hidCfgSeenSeq.store(seq, std::memory_order_release);
        }
    }

    // 1. DLLs de XInput já carregadas + observador de carregamento dinâmico
    if (has_flag(sf::HookFlag_XInputIsolation)) {
        const wchar_t* xiNames[] = {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll", L"xinputuap.dll"};
        for (const wchar_t* name : xiNames) {
            if (HMODULE mod = GetModuleHandleW(name)) {
                attach_xinput_module(mod, name, false);
            }
        }
        if (HMODULE mm = GetModuleHandleW(L"winmm.dll")) {
            attach_winmm_module(mm, false);
        }
    }

    if (has_flag(sf::HookFlag_DirectInputFilter)) {
        if (HMODULE di = GetModuleHandleW(L"dinput8.dll")) {
            attach_dinput8_module(di, false);
        }
        if (HMODULE di7 = GetModuleHandleW(L"dinput.dll")) {
            attach_dinput_legacy_module(di7, false);
        }
    }

    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    void* loadExAddr = kb ? reinterpret_cast<void*>(GetProcAddress(kb, "LoadLibraryExW")) : nullptr;
    if (!loadExAddr) {
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        loadExAddr = k32 ? reinterpret_cast<void*>(GetProcAddress(k32, "LoadLibraryExW")) : nullptr;
    }
    if (loadExAddr && MH_CreateHook(loadExAddr, reinterpret_cast<void*>(&Detour_LoadLibraryExW),
                                    reinterpret_cast<void**>(&g_origLoadLibraryExW)) == MH_OK) {
        hook_log("Installed LoadLibraryExW watcher for dynamic XInput/DirectInput loads.");
        if (has_flag(sf::HookFlag_XInputIsolation)) record_active_hook_flag(sf::HookFlag_XInputIsolation);
    }

    // 2. Bloqueia o WinRT Windows.Gaming.Input (combase!RoGetActivationFactory)
    if (has_flag(sf::HookFlag_BlockWinRtGamepad)) {
        HMODULE combase = GetModuleHandleW(L"combase.dll");
        if (!combase) combase = LoadLibraryW(L"combase.dll");
        if (combase) {
            g_fnWindowsGetStringRawBuffer = reinterpret_cast<WindowsGetStringRawBufferFn>(
                reinterpret_cast<void*>(GetProcAddress(combase, "WindowsGetStringRawBuffer")));
            void* roAddr = reinterpret_cast<void*>(GetProcAddress(combase, "RoGetActivationFactory"));
            if (roAddr && g_fnWindowsGetStringRawBuffer &&
                MH_CreateHook(roAddr, reinterpret_cast<void*>(&Detour_RoGetActivationFactory),
                              reinterpret_cast<void**>(&g_origRoGetActivationFactory)) == MH_OK) {
                record_active_hook_flag(sf::HookFlag_BlockWinRtGamepad);
                hook_log("Installed combase!RoGetActivationFactory WinRT Windows.Gaming.Input blocker.");
            }
        }
    }

    // 3. Isolamento de HID no RawInput + entrega em segundo plano (RIDEV_INPUTSINK) + bloqueio de HID no CreateFileW
    if (has_flag(sf::HookFlag_RawInputFilter) || has_flag(sf::HookFlag_BlockKbmInput)) {
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        if (!u32) u32 = LoadLibraryW(L"user32.dll");
        if (u32) {
            auto hook_u32 = [&](const char* name, void* detour, void** orig) -> bool {
                void* a = reinterpret_cast<void*>(GetProcAddress(u32, name));
                return a && MH_CreateHook(a, detour, orig) == MH_OK;
            };
            bool rawOk = false;
            rawOk |= hook_u32("GetRawInputDeviceList",   reinterpret_cast<void*>(&Detour_GetRawInputDeviceList),   reinterpret_cast<void**>(&g_origGetRawInputDeviceList));
            rawOk |= hook_u32("GetRawInputDeviceInfoW",  reinterpret_cast<void*>(&Detour_GetRawInputDeviceInfoW),  reinterpret_cast<void**>(&g_origGetRawInputDeviceInfoW));
            rawOk |= hook_u32("RegisterRawInputDevices", reinterpret_cast<void*>(&Detour_RegisterRawInputDevices), reinterpret_cast<void**>(&g_origRegisterRawInputDevices));
            rawOk |= hook_u32("GetRawInputData",         reinterpret_cast<void*>(&Detour_GetRawInputData),         reinterpret_cast<void**>(&g_origGetRawInputData));
            rawOk |= hook_u32("GetRawInputBuffer",       reinterpret_cast<void*>(&Detour_GetRawInputBuffer),       reinterpret_cast<void**>(&g_origGetRawInputBuffer));
            if (rawOk) {
                if (has_flag(sf::HookFlag_RawInputFilter)) record_active_hook_flag(sf::HookFlag_RawInputFilter);
                if (has_flag(sf::HookFlag_BlockKbmInput))  record_active_hook_flag(sf::HookFlag_BlockKbmInput);
                hook_log("Installed full RawInput HID isolation + RIDEV_INPUTSINK hooks.");
            }
        }

        // Instalado sempre que o filtro está ligado: a lista de HIDs bloqueados pode ganhar caminhos ao vivo
        // (controle reconectado), e o desvio é barato para caminhos que não são \\?\hid#
        if (has_flag(sf::HookFlag_RawInputFilter)) {
            void* cfAddr = kb ? reinterpret_cast<void*>(GetProcAddress(kb, "CreateFileW")) : nullptr;
            if (!cfAddr) {
                HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
                cfAddr = k32 ? reinterpret_cast<void*>(GetProcAddress(k32, "CreateFileW")) : nullptr;
            }
            if (cfAddr && MH_CreateHook(cfAddr, reinterpret_cast<void*>(&Detour_CreateFileW),
                                        reinterpret_cast<void**>(&g_origCreateFileW)) == MH_OK) {
                hook_log("Installed CreateFileW HID gamepad path filter.");
            }
        }
    }

    return true;
}

}  // namespace sf::hook
