#include "hook/hook_state.hpp"

#include <MinHook.h>
#include <mmdeviceapi.h>
#include <objbase.h>
#include <windows.h>

#include <atomic>

namespace sf::hook {

namespace {

const CLSID kClsidMMDeviceEnumerator = {
    0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
const IID kIidIMMDeviceEnumerator = {
    0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};

using GetDefaultAudioEndpointFn = HRESULT(STDMETHODCALLTYPE*)(IMMDeviceEnumerator*, EDataFlow, ERole, IMMDevice**);
using CoCreateInstanceFn        = HRESULT(WINAPI*)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);
using CoCreateInstanceExFn      = HRESULT(WINAPI*)(REFCLSID, LPUNKNOWN, DWORD, COSERVERINFO*, DWORD, MULTI_QI*);

GetDefaultAudioEndpointFn g_origGetDefaultAudioEndpoint   = nullptr;
CoCreateInstanceFn        g_origCoCreateInstanceOle32     = nullptr;
CoCreateInstanceFn        g_origCoCreateInstanceCombase   = nullptr;
CoCreateInstanceExFn      g_origCoCreateInstanceExCombase = nullptr;
std::atomic<bool>         g_endpointHookInstalled{false};
TlsSlot                   g_audioTls{};

HRESULT STDMETHODCALLTYPE Detour_GetDefaultAudioEndpoint(
    IMMDeviceEnumerator* self, EDataFlow dataFlow, ERole role, IMMDevice** ppEndpoint) {
    if (is_active() && has_flag(sf::HookFlag_AudioRoute) &&
        dataFlow == eRender && state().cfg.audioDeviceId[0] != L'\0' && self && ppEndpoint) {
        TlsReentryGuard guard(g_audioTls);
        if (guard.entered) {
            IMMDevice* chosen = nullptr;
            const HRESULT hr = self->GetDevice(state().cfg.audioDeviceId, &chosen);
            if (SUCCEEDED(hr) && chosen) {
                DWORD devState = 0;
                // Só direciona para um dispositivo de áudio ATIVO; se o headset/HDMI foi desconectado, volta para o padrão sem problema!
                if (SUCCEEDED(chosen->GetState(&devState)) && devState == DEVICE_STATE_ACTIVE) {
                    *ppEndpoint = chosen;
                    if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->audioRouteCount);
                    return S_OK;
                }
                chosen->Release();
            }
        }
        // Dispositivo escolhido desconectado ou indisponível -> volta para o padrão do Windows sem problema
    }
    return g_origGetDefaultAudioEndpoint
               ? g_origGetDefaultAudioEndpoint(self, dataFlow, role, ppEndpoint)
               : E_FAIL;
}

void attach_mmdevice_vtable(IMMDeviceEnumerator* enumerator) {
    if (!enumerator || g_endpointHookInstalled.exchange(true)) return;
    // vtable do IMMDeviceEnumerator:
    // [0] QueryInterface, [1] AddRef, [2] Release, [3] EnumAudioEndpoints, [4] GetDefaultAudioEndpoint
    void** vtable = *reinterpret_cast<void***>(enumerator);
    if (!vtable || !vtable[4]) {
        g_endpointHookInstalled.store(false);
        return;
    }
    void* target = vtable[4];
    if (MH_CreateHook(target, reinterpret_cast<void*>(&Detour_GetDefaultAudioEndpoint),
                      reinterpret_cast<void**>(&g_origGetDefaultAudioEndpoint)) == MH_OK) {
        MH_EnableHook(target);
        record_active_hook_flag(sf::HookFlag_AudioRoute);
        hook_log("Hooked IMMDeviceEnumerator::GetDefaultAudioEndpoint for per-instance audio routing.");
    } else {
        g_endpointHookInstalled.store(false);
    }
}

HRESULT WINAPI Detour_CoCreateInstanceOle32(REFCLSID rclsid, LPUNKNOWN pUnkOuter, DWORD dwClsContext, REFIID riid, LPVOID* ppv) {
    const HRESULT hr = g_origCoCreateInstanceOle32
                           ? g_origCoCreateInstanceOle32(rclsid, pUnkOuter, dwClsContext, riid, ppv)
                           : E_FAIL;
    if (SUCCEEDED(hr) && ppv && *ppv &&
        IsEqualCLSID(rclsid, kClsidMMDeviceEnumerator) &&
        IsEqualIID(riid, kIidIMMDeviceEnumerator)) {
        attach_mmdevice_vtable(reinterpret_cast<IMMDeviceEnumerator*>(*ppv));
    }
    return hr;
}

HRESULT WINAPI Detour_CoCreateInstanceCombase(REFCLSID rclsid, LPUNKNOWN pUnkOuter, DWORD dwClsContext, REFIID riid, LPVOID* ppv) {
    const HRESULT hr = g_origCoCreateInstanceCombase
                           ? g_origCoCreateInstanceCombase(rclsid, pUnkOuter, dwClsContext, riid, ppv)
                           : E_FAIL;
    if (SUCCEEDED(hr) && ppv && *ppv &&
        IsEqualCLSID(rclsid, kClsidMMDeviceEnumerator) &&
        IsEqualIID(riid, kIidIMMDeviceEnumerator)) {
        attach_mmdevice_vtable(reinterpret_cast<IMMDeviceEnumerator*>(*ppv));
    }
    return hr;
}

HRESULT WINAPI Detour_CoCreateInstanceExCombase(REFCLSID rclsid, LPUNKNOWN pUnkOuter, DWORD dwClsCtx,
                                                COSERVERINFO* pServerInfo, DWORD dwCount, MULTI_QI* pResults) {
    const HRESULT hr = g_origCoCreateInstanceExCombase
                           ? g_origCoCreateInstanceExCombase(rclsid, pUnkOuter, dwClsCtx, pServerInfo, dwCount, pResults)
                           : E_FAIL;
    if (SUCCEEDED(hr) && pResults && dwCount > 0 && IsEqualCLSID(rclsid, kClsidMMDeviceEnumerator)) {
        for (DWORD i = 0; i < dwCount; ++i) {
            if (pResults[i].pIID && SUCCEEDED(pResults[i].hr) && pResults[i].pItf &&
                IsEqualIID(*pResults[i].pIID, kIidIMMDeviceEnumerator)) {
                attach_mmdevice_vtable(reinterpret_cast<IMMDeviceEnumerator*>(pResults[i].pItf));
                break;
            }
        }
    }
    return hr;
}

}  // namespace

bool install_audio_route_hooks() {
    g_audioTls.init();
    if (state().cfg.audioDeviceId[0] == L'\0') return true;

    bool ok = false;
    // No Windows 10/11 o ole32!CoCreateInstance é só um encaminhamento para o combase!CoCreateInstance: o
    // GetProcAddress devolve o MESMO endereço nos dois. Cria o hook uma vez só e trata MH_ERROR_ALREADY_CREATED
    // como "já interceptado" (o detour do ole32 e o do combase fazem exatamente a mesma coisa).
    auto hook_once = [&](void* addr, void* detour, void** orig) {
        if (!addr) return;
        const MH_STATUS st = MH_CreateHook(addr, detour, orig);
        if (st == MH_OK || st == MH_ERROR_ALREADY_CREATED) ok = true;
    };

    void* ole32CoCreate = nullptr;
    HMODULE ole32 = GetModuleHandleW(L"ole32.dll");
    if (!ole32) ole32 = LoadLibraryW(L"ole32.dll");
    if (ole32) {
        ole32CoCreate = reinterpret_cast<void*>(GetProcAddress(ole32, "CoCreateInstance"));
        hook_once(ole32CoCreate, reinterpret_cast<void*>(&Detour_CoCreateInstanceOle32),
                  reinterpret_cast<void**>(&g_origCoCreateInstanceOle32));
    }

    HMODULE combase = GetModuleHandleW(L"combase.dll");
    if (!combase) combase = LoadLibraryW(L"combase.dll");
    if (combase) {
        void* addr = reinterpret_cast<void*>(GetProcAddress(combase, "CoCreateInstance"));
        if (addr && addr != ole32CoCreate) {
            hook_once(addr, reinterpret_cast<void*>(&Detour_CoCreateInstanceCombase),
                      reinterpret_cast<void**>(&g_origCoCreateInstanceCombase));
        }
        void* addrEx = reinterpret_cast<void*>(GetProcAddress(combase, "CoCreateInstanceEx"));
        hook_once(addrEx, reinterpret_cast<void*>(&Detour_CoCreateInstanceExCombase),
                  reinterpret_cast<void**>(&g_origCoCreateInstanceExCombase));
    }

    if (ok) {
        hook_log("Installed COM CoCreateInstance/Ex audio routing watcher.");
    }
    return ok;
}

}  // namespace sf::hook
