// Direct3D 9 (jogos de ~2004 a ~2012): troca o pedido de tela cheia exclusiva por janela, como o hook do DXGI faz
// com D3D10/11/12. Sem isso a resolução do monitor muda, a tela pisca e só uma cópia do jogo fica visível.
// Usa a mesma flag do DXGI (HookFlag_DxgiNoFullscreen = "sem tela cheia exclusiva").
#include "hook/hook_logic.hpp"
#include "hook/hook_state.hpp"

#include <MinHook.h>
#include <d3d9.h>
#include <windows.h>

#include <atomic>

namespace sf::hook {

namespace {

// Índices de vtable (ordem dos métodos em d3d9.h):
//   IDirect3D9::CreateDevice = [16], IDirect3D9Ex::CreateDeviceEx = [20]
//   IDirect3DDevice9::Reset  = [16], IDirect3DDevice9Ex::ResetEx  = [132]
constexpr int kD3D9CreateDevice   = 16;
constexpr int kD3D9CreateDeviceEx = 20;
constexpr int kDev9Reset          = 16;
constexpr int kDev9ResetEx        = 132;

using Direct3DCreate9Fn   = IDirect3D9*(WINAPI*)(UINT);
using Direct3DCreate9ExFn = HRESULT(WINAPI*)(UINT, IDirect3D9Ex**);
using CreateDevice9Fn     = HRESULT(STDMETHODCALLTYPE*)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*,
                                                        IDirect3DDevice9**);
using CreateDeviceEx9Fn   = HRESULT(STDMETHODCALLTYPE*)(IDirect3D9Ex*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*,
                                                        D3DDISPLAYMODEEX*, IDirect3DDevice9Ex**);
using Reset9Fn            = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
using ResetEx9Fn          = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9Ex*, D3DPRESENT_PARAMETERS*, D3DDISPLAYMODEEX*);

Direct3DCreate9Fn   g_origCreate9       = nullptr;
Direct3DCreate9ExFn g_origCreate9Ex     = nullptr;
CreateDevice9Fn     g_origCreateDevice9 = nullptr;
CreateDeviceEx9Fn   g_origCreateDeviceEx9 = nullptr;
Reset9Fn            g_origReset9        = nullptr;
ResetEx9Fn          g_origResetEx9      = nullptr;

std::atomic<bool>  g_d3d9ExportsHooked{false};
std::atomic<void*> g_createDevice9At{nullptr};
std::atomic<void*> g_createDeviceEx9At{nullptr};
std::atomic<void*> g_reset9At{nullptr};
std::atomic<void*> g_resetEx9At{nullptr};
std::atomic<int>   g_d3d9LogCount{0};

// Hook numa entrada de vtable, uma vez só por método (todos os objetos do d3d9.dll dividem a mesma vtable)
bool hook_vtbl_slot(void* obj, int idx, void* detour, void** orig, std::atomic<void*>& hookedAt) {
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

// true se trocou tela cheia por janela
bool make_windowed(D3DPRESENT_PARAMETERS* pp, const char* where) {
    if (!pp || !is_active() || !has_flag(sf::HookFlag_DxgiNoFullscreen)) return false;
    const UINT w = pp->BackBufferWidth, h = pp->BackBufferHeight;
    if (!logic::force_windowed_present_params(*pp)) return false;
    if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->dxgiFullscreenBlocks);
    if (g_d3d9LogCount.fetch_add(1) < 8) {
        hook_log("D3D9 %s: exclusive fullscreen %ux%u -> windowed.", where, w, h);
    }
    return true;
}

HRESULT STDMETHODCALLTYPE Detour_Reset9(IDirect3DDevice9* self, D3DPRESENT_PARAMETERS* pp) {
    make_windowed(pp, "Reset");
    return g_origReset9 ? g_origReset9(self, pp) : E_FAIL;
}

HRESULT STDMETHODCALLTYPE Detour_ResetEx9(IDirect3DDevice9Ex* self, D3DPRESENT_PARAMETERS* pp, D3DDISPLAYMODEEX* mode) {
    if (make_windowed(pp, "ResetEx")) mode = nullptr;  // em janela o modo de tela cheia tem que ser NULL
    return g_origResetEx9 ? g_origResetEx9(self, pp, mode) : E_FAIL;
}

void hook_device(IDirect3DDevice9* dev, bool isEx) {
    hook_vtbl_slot(dev, kDev9Reset, reinterpret_cast<void*>(&Detour_Reset9), reinterpret_cast<void**>(&g_origReset9),
                   g_reset9At);
    if (isEx) {
        hook_vtbl_slot(dev, kDev9ResetEx, reinterpret_cast<void*>(&Detour_ResetEx9),
                       reinterpret_cast<void**>(&g_origResetEx9), g_resetEx9At);
    }
}

HRESULT STDMETHODCALLTYPE Detour_CreateDevice9(IDirect3D9* self, UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags,
                                               D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out) {
    make_windowed(pp, "CreateDevice");
    const HRESULT hr = g_origCreateDevice9 ? g_origCreateDevice9(self, adapter, type, focus, flags, pp, out) : E_FAIL;
    if (SUCCEEDED(hr) && out && *out) hook_device(*out, false);
    return hr;
}

HRESULT STDMETHODCALLTYPE Detour_CreateDeviceEx9(IDirect3D9Ex* self, UINT adapter, D3DDEVTYPE type, HWND focus,
                                                 DWORD flags, D3DPRESENT_PARAMETERS* pp, D3DDISPLAYMODEEX* mode,
                                                 IDirect3DDevice9Ex** out) {
    if (make_windowed(pp, "CreateDeviceEx")) mode = nullptr;
    const HRESULT hr = g_origCreateDeviceEx9 ? g_origCreateDeviceEx9(self, adapter, type, focus, flags, pp, mode, out)
                                             : E_FAIL;
    if (SUCCEEDED(hr) && out && *out) hook_device(*out, true);
    return hr;
}

void hook_d3d9_object(void* d3d, bool isEx) {
    if (!d3d || !is_active() || !has_flag(sf::HookFlag_DxgiNoFullscreen)) return;
    hook_vtbl_slot(d3d, kD3D9CreateDevice, reinterpret_cast<void*>(&Detour_CreateDevice9),
                   reinterpret_cast<void**>(&g_origCreateDevice9), g_createDevice9At);
    if (isEx) {
        hook_vtbl_slot(d3d, kD3D9CreateDeviceEx, reinterpret_cast<void*>(&Detour_CreateDeviceEx9),
                       reinterpret_cast<void**>(&g_origCreateDeviceEx9), g_createDeviceEx9At);
    }
}

IDirect3D9* WINAPI Detour_Direct3DCreate9(UINT sdk) {
    IDirect3D9* d3d = g_origCreate9 ? g_origCreate9(sdk) : nullptr;
    hook_d3d9_object(d3d, false);
    return d3d;
}

HRESULT WINAPI Detour_Direct3DCreate9Ex(UINT sdk, IDirect3D9Ex** out) {
    const HRESULT hr = g_origCreate9Ex ? g_origCreate9Ex(sdk, out) : E_FAIL;
    if (SUCCEEDED(hr) && out) hook_d3d9_object(*out, true);
    return hr;
}

bool attach_d3d9_module(HMODULE mod, bool enableImmediately) {
    if (!mod || g_d3d9ExportsHooked.exchange(true)) return false;
    bool any = false;
    auto try_hook = [&](const char* name, void* detour, void** orig) {
        if (void* addr = reinterpret_cast<void*>(GetProcAddress(mod, name))) {
            if (MH_CreateHook(addr, detour, orig) == MH_OK) {
                if (enableImmediately) MH_EnableHook(addr);
                any = true;
            }
        }
    };
    try_hook("Direct3DCreate9",   reinterpret_cast<void*>(&Detour_Direct3DCreate9),   reinterpret_cast<void**>(&g_origCreate9));
    try_hook("Direct3DCreate9Ex", reinterpret_cast<void*>(&Detour_Direct3DCreate9Ex), reinterpret_cast<void**>(&g_origCreate9Ex));
    if (any) {
        record_active_hook_flag(sf::HookFlag_DxgiNoFullscreen);
        hook_log("Installed D3D9 anti-exclusive-fullscreen hooks (Direct3DCreate9/Ex).");
        return true;
    }
    g_d3d9ExportsHooked.store(false);
    return false;
}

}  // namespace

bool is_d3d9_exports_hooked() {
    return g_d3d9ExportsHooked.load(std::memory_order_acquire);
}

void on_module_loaded_d3d9(HMODULE mod) {
    if (has_flag(sf::HookFlag_DxgiNoFullscreen)) attach_d3d9_module(mod, true);
}

bool install_d3d9_hooks() {
    if (HMODULE mod = GetModuleHandleW(L"d3d9.dll")) attach_d3d9_module(mod, false);
    if (HMODULE mod = GetModuleHandleW(L"d3d8.dll")) on_module_loaded_d3d8(mod, false);
    // Sem o d3d9.dll/d3d8.dll carregado ainda: o observador de LoadLibraryExW em hooks_xinput.cpp chama
    // on_module_loaded_d3d9/d3d8 depois que eles aparecem
    return true;
}

}  // namespace sf::hook
