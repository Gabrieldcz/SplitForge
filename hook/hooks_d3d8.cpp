// Direct3D 8 (jogos de ~2001 a ~2004): troca o pedido de tela cheia exclusiva por janela. Fica separado do
// hooks_d3d9.cpp porque os cabeçalhos d3d8.h e d3d9.h definem os mesmos tipos.
#include "hook/hook_logic.hpp"
#include "hook/hook_state.hpp"

#include <MinHook.h>
#include <d3d8.h>
#include <windows.h>

#include <atomic>

namespace sf::hook {

namespace {

// Índices de vtable (ordem dos métodos em d3d8.h): IDirect3D8::CreateDevice = [15], IDirect3DDevice8::Reset = [14]
constexpr int kD3D8CreateDevice = 15;
constexpr int kDev8Reset        = 14;

using Direct3DCreate8Fn = IDirect3D8*(WINAPI*)(UINT);
using CreateDevice8Fn   = HRESULT(STDMETHODCALLTYPE*)(IDirect3D8*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*,
                                                      IDirect3DDevice8**);
using Reset8Fn          = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice8*, D3DPRESENT_PARAMETERS*);

Direct3DCreate8Fn g_origCreate8       = nullptr;
CreateDevice8Fn   g_origCreateDevice8 = nullptr;
Reset8Fn          g_origReset8        = nullptr;

std::atomic<bool>  g_d3d8ExportsHooked{false};
std::atomic<void*> g_createDevice8At{nullptr};
std::atomic<void*> g_reset8At{nullptr};
std::atomic<int>   g_d3d8LogCount{0};

bool hook_vtbl_slot8(void* obj, int idx, void* detour, void** orig, std::atomic<void*>& hookedAt) {
    if (!obj) return false;
    void** vt = *reinterpret_cast<void***>(obj);
    void* target = vt ? vt[idx] : nullptr;
    if (!target) return false;
    void* expected = nullptr;
    if (!hookedAt.compare_exchange_strong(expected, target)) return false;
    if (MH_CreateHook(target, detour, orig) != MH_OK || MH_EnableHook(target) != MH_OK) {
        hookedAt.store(nullptr);
        return false;
    }
    return true;
}

void make_windowed8(D3DPRESENT_PARAMETERS* pp, const char* where) {
    if (!pp || !is_active() || !has_flag(sf::HookFlag_DxgiNoFullscreen)) return;
    const UINT w = pp->BackBufferWidth, h = pp->BackBufferHeight;
    if (!logic::force_windowed_present_params(*pp)) return;
    if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->dxgiFullscreenBlocks);
    if (g_d3d8LogCount.fetch_add(1) < 8) hook_log("D3D8 %s: exclusive fullscreen %ux%u -> windowed.", where, w, h);
}

HRESULT STDMETHODCALLTYPE Detour_Reset8(IDirect3DDevice8* self, D3DPRESENT_PARAMETERS* pp) {
    make_windowed8(pp, "Reset");
    return g_origReset8 ? g_origReset8(self, pp) : E_FAIL;
}

HRESULT STDMETHODCALLTYPE Detour_CreateDevice8(IDirect3D8* self, UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags,
                                               D3DPRESENT_PARAMETERS* pp, IDirect3DDevice8** out) {
    make_windowed8(pp, "CreateDevice");
    const HRESULT hr = g_origCreateDevice8 ? g_origCreateDevice8(self, adapter, type, focus, flags, pp, out) : E_FAIL;
    if (SUCCEEDED(hr) && out && *out) {
        hook_vtbl_slot8(*out, kDev8Reset, reinterpret_cast<void*>(&Detour_Reset8), reinterpret_cast<void**>(&g_origReset8),
                        g_reset8At);
    }
    return hr;
}

IDirect3D8* WINAPI Detour_Direct3DCreate8(UINT sdk) {
    IDirect3D8* d3d = g_origCreate8 ? g_origCreate8(sdk) : nullptr;
    if (d3d && is_active() && has_flag(sf::HookFlag_DxgiNoFullscreen)) {
        hook_vtbl_slot8(d3d, kD3D8CreateDevice, reinterpret_cast<void*>(&Detour_CreateDevice8),
                        reinterpret_cast<void**>(&g_origCreateDevice8), g_createDevice8At);
    }
    return d3d;
}

}  // namespace

bool is_d3d8_exports_hooked() {
    return g_d3d8ExportsHooked.load(std::memory_order_acquire);
}

void on_module_loaded_d3d8(HMODULE mod, bool enableImmediately) {
    if (!mod || !has_flag(sf::HookFlag_DxgiNoFullscreen) || g_d3d8ExportsHooked.exchange(true)) return;
    void* addr = reinterpret_cast<void*>(GetProcAddress(mod, "Direct3DCreate8"));
    if (addr && MH_CreateHook(addr, reinterpret_cast<void*>(&Detour_Direct3DCreate8),
                              reinterpret_cast<void**>(&g_origCreate8)) == MH_OK) {
        if (enableImmediately) MH_EnableHook(addr);
        record_active_hook_flag(sf::HookFlag_DxgiNoFullscreen);
        hook_log("Installed D3D8 anti-exclusive-fullscreen hook (Direct3DCreate8).");
        return;
    }
    g_d3d8ExportsHooked.store(false);
}

}  // namespace sf::hook
