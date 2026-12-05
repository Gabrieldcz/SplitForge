#include "hook/hook_state.hpp"

#include <MinHook.h>
#include <dxgi1_2.h>
#include <windows.h>

#include <atomic>

namespace sf::hook {

namespace {

// Índices de vtable COM conferidos com dxgi.h / dxgi1_2.h do Windows SDK do MinGW:
//   IDXGIFactory::MakeWindowAssociation   = [8]
//   IDXGIFactory::CreateSwapChain         = [10]
//   IDXGIFactory2::CreateSwapChainForHwnd = [15]
//   IDXGISwapChain::SetFullscreenState    = [10]
//   IDXGISwapChain::ResizeTarget          = [14]

using CreateDXGIFactoryFn  = HRESULT(WINAPI*)(REFIID, void**);
using CreateDXGIFactory2Fn = HRESULT(WINAPI*)(UINT, REFIID, void**);

using MakeWindowAssociationFn  = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, HWND, UINT);
using CreateSwapChainFn        = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateSwapChainForHwndFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                             const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using SetFullscreenStateFn     = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL, IDXGIOutput*);
using ResizeTargetFn           = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, const DXGI_MODE_DESC*);

CreateDXGIFactoryFn      g_origCreateDXGIFactory     = nullptr;
CreateDXGIFactoryFn      g_origCreateDXGIFactory1    = nullptr;
CreateDXGIFactory2Fn     g_origCreateDXGIFactory2    = nullptr;

MakeWindowAssociationFn  g_origMakeWindowAssociation  = nullptr;
CreateSwapChainFn        g_origCreateSwapChain        = nullptr;
CreateSwapChainForHwndFn g_origCreateSwapChainForHwnd = nullptr;
SetFullscreenStateFn     g_origSetFullscreenState     = nullptr;
ResizeTargetFn           g_origResizeTarget           = nullptr;

std::atomic<bool> g_dxgiExportsHooked{false};
std::atomic<bool> g_factoryVtblHooked{false};
std::atomic<bool> g_factory2VtblHooked{false};
std::atomic<bool> g_swapChainVtblHooked{false};
std::atomic<int>  g_dxgiLogCount{0};

void hook_swapchain_vtable(IDXGISwapChain* sc);

sf::SharedRect live_dxgi_target_rect() {
    auto& st = state();
    return sf::read_live_target_rect(st.sharedCfg, st.cfg.targetRect);
}

HRESULT STDMETHODCALLTYPE Detour_SetFullscreenState(IDXGISwapChain* self, BOOL Fullscreen, IDXGIOutput* pTarget) {
    if (is_active() && has_flag(sf::HookFlag_DxgiNoFullscreen) && Fullscreen) {
        if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->dxgiFullscreenBlocks);
        if (g_dxgiLogCount.fetch_add(1) < 8) {
            hook_log("Blocked IDXGISwapChain::SetFullscreenState(TRUE) -> keeping windowed.");
        }
        // Swapchains DX11/DX12 em modelo Flip podem falhar ou resetar se SetFullscreenState(FALSE) for chamado já em janela;
        // confere primeiro o estado de tela cheia atual e retorna S_OK direto quando já está em janela!
        if (self) {
            BOOL curFs = FALSE;
            IDXGIOutput* curOut = nullptr;
            const HRESULT qhr = self->GetFullscreenState(&curFs, &curOut);
            if (curOut) curOut->Release();
            if (SUCCEEDED(qhr) && !curFs) {
                return S_OK;
            }
        }
        return g_origSetFullscreenState ? g_origSetFullscreenState(self, FALSE, nullptr) : S_OK;
    }
    return g_origSetFullscreenState ? g_origSetFullscreenState(self, Fullscreen, pTarget) : E_FAIL;
}

HRESULT STDMETHODCALLTYPE Detour_ResizeTarget(IDXGISwapChain* self, const DXGI_MODE_DESC* pNewTargetParameters) {
    if (is_active() && has_flag(sf::HookFlag_DxgiNoFullscreen) && pNewTargetParameters) {
        const sf::SharedRect tr = live_dxgi_target_rect();
        if (tr.valid()) {
            DXGI_MODE_DESC clamped = *pNewTargetParameters;
            clamped.Width  = static_cast<UINT>(tr.width);
            clamped.Height = static_cast<UINT>(tr.height);
            return g_origResizeTarget ? g_origResizeTarget(self, &clamped) : S_OK;
        }
    }
    return g_origResizeTarget ? g_origResizeTarget(self, pNewTargetParameters) : E_FAIL;
}

void hook_swapchain_vtable(IDXGISwapChain* sc) {
    if (!sc || g_swapChainVtblHooked.exchange(true)) return;
    void** vt = *reinterpret_cast<void***>(sc);
    bool any = false;
    if (vt && vt[10]) {
        if (MH_CreateHook(vt[10], reinterpret_cast<void*>(&Detour_SetFullscreenState),
                          reinterpret_cast<void**>(&g_origSetFullscreenState)) == MH_OK) {
            MH_EnableHook(vt[10]);
            any = true;
            hook_log("Hooked IDXGISwapChain::SetFullscreenState (vtable[10]).");
        }
    }
    if (vt && vt[14]) {
        if (MH_CreateHook(vt[14], reinterpret_cast<void*>(&Detour_ResizeTarget),
                          reinterpret_cast<void**>(&g_origResizeTarget)) == MH_OK) {
            MH_EnableHook(vt[14]);
            any = true;
            hook_log("Hooked IDXGISwapChain::ResizeTarget (vtable[14]).");
        }
    }
    if (!any) {
        g_swapChainVtblHooked.store(false);
    }
}

HRESULT STDMETHODCALLTYPE Detour_MakeWindowAssociation(IDXGIFactory* self, HWND hwnd, UINT flags) {
    if (is_active() && has_flag(sf::HookFlag_DxgiNoFullscreen)) {
        flags |= DXGI_MWA_NO_ALT_ENTER;
    }
    return g_origMakeWindowAssociation ? g_origMakeWindowAssociation(self, hwnd, flags) : E_FAIL;
}

HRESULT STDMETHODCALLTYPE Detour_CreateSwapChain(IDXGIFactory* self, IUnknown* pDevice,
                                                 DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain) {
    DXGI_SWAP_CHAIN_DESC localDesc{};
    DXGI_SWAP_CHAIN_DESC* useDesc = pDesc;

    if (is_active() && has_flag(sf::HookFlag_DxgiNoFullscreen) && pDesc) {
        localDesc = *pDesc;
        if (!localDesc.Windowed || (localDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH)) {
            localDesc.Windowed = TRUE;
            localDesc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
            useDesc = &localDesc;
            if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->dxgiFullscreenBlocks);
            if (g_dxgiLogCount.fetch_add(1) < 8) {
                hook_log("Forced IDXGIFactory::CreateSwapChain Windowed=TRUE (%ux%u).",
                         localDesc.BufferDesc.Width, localDesc.BufferDesc.Height);
            }
        }
    }

    const HRESULT hr = g_origCreateSwapChain ? g_origCreateSwapChain(self, pDevice, useDesc, ppSwapChain) : E_FAIL;
    if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
        hook_swapchain_vtable(*ppSwapChain);
        if (is_active() && has_flag(sf::HookFlag_DxgiNoFullscreen) && useDesc && useDesc->OutputWindow && g_origMakeWindowAssociation) {
            g_origMakeWindowAssociation(self, useDesc->OutputWindow, DXGI_MWA_NO_ALT_ENTER);
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Detour_CreateSwapChainForHwnd(IDXGIFactory2* self, IUnknown* pDevice, HWND hWnd,
                                                        const DXGI_SWAP_CHAIN_DESC1* pDesc,
                                                        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                                        IDXGIOutput* pRestrictToOutput, IDXGISwapChain1** ppSwapChain) {
    DXGI_SWAP_CHAIN_DESC1 localDesc{};
    const DXGI_SWAP_CHAIN_DESC1* useDesc = pDesc;
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC localFs{};
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* useFs = pFullscreenDesc;

    if (is_active() && has_flag(sf::HookFlag_DxgiNoFullscreen)) {
        if (pDesc && (pDesc->Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH)) {
            localDesc = *pDesc;
            localDesc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
            useDesc = &localDesc;
        }
        if (pFullscreenDesc && !pFullscreenDesc->Windowed) {
            localFs = *pFullscreenDesc;
            localFs.Windowed = TRUE;
            useFs = &localFs;
            if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->dxgiFullscreenBlocks);
            if (g_dxgiLogCount.fetch_add(1) < 8) {
                hook_log("Forced IDXGIFactory2::CreateSwapChainForHwnd Windowed=TRUE.");
            }
        }
    }

    const HRESULT hr = g_origCreateSwapChainForHwnd
                           ? g_origCreateSwapChainForHwnd(self, pDevice, hWnd, useDesc, useFs, pRestrictToOutput, ppSwapChain)
                           : E_FAIL;
    if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
        hook_swapchain_vtable(*ppSwapChain);
        if (is_active() && has_flag(sf::HookFlag_DxgiNoFullscreen) && hWnd && g_origMakeWindowAssociation) {
            g_origMakeWindowAssociation(self, hWnd, DXGI_MWA_NO_ALT_ENTER);
        }
    }
    return hr;
}

void inspect_and_hook_factory(IUnknown* unk) {
    if (!unk) return;

    // 1. Hook nos slots [8] e [10] da vtable base do IDXGIFactory
    if (!g_factoryVtblHooked.exchange(true)) {
        IDXGIFactory* fac = nullptr;
        if (SUCCEEDED(unk->QueryInterface(IID_IDXGIFactory, reinterpret_cast<void**>(&fac))) && fac) {
            void** vt = *reinterpret_cast<void***>(fac);
            bool any = false;
            if (vt && vt[8] && MH_CreateHook(vt[8], reinterpret_cast<void*>(&Detour_MakeWindowAssociation),
                                             reinterpret_cast<void**>(&g_origMakeWindowAssociation)) == MH_OK) {
                MH_EnableHook(vt[8]);
                any = true;
            }
            if (vt && vt[10] && MH_CreateHook(vt[10], reinterpret_cast<void*>(&Detour_CreateSwapChain),
                                              reinterpret_cast<void**>(&g_origCreateSwapChain)) == MH_OK) {
                MH_EnableHook(vt[10]);
                any = true;
            }
            fac->Release();
            if (any) {
                record_active_hook_flag(sf::HookFlag_DxgiNoFullscreen);
                hook_log("Hooked IDXGIFactory::CreateSwapChain & MakeWindowAssociation.");
            } else {
                g_factoryVtblHooked.store(false);
            }
        } else {
            g_factoryVtblHooked.store(false);
        }
    }

    // 2. Hook no IDXGIFactory2::CreateSwapChainForHwnd [15] só se o QI confirmar IDXGIFactory2
    if (!g_factory2VtblHooked.exchange(true)) {
        IDXGIFactory2* fac2 = nullptr;
        if (SUCCEEDED(unk->QueryInterface(IID_IDXGIFactory2, reinterpret_cast<void**>(&fac2))) && fac2) {
            void** vt = *reinterpret_cast<void***>(fac2);
            bool ok = false;
            if (vt && vt[15] && MH_CreateHook(vt[15], reinterpret_cast<void*>(&Detour_CreateSwapChainForHwnd),
                                              reinterpret_cast<void**>(&g_origCreateSwapChainForHwnd)) == MH_OK) {
                MH_EnableHook(vt[15]);
                ok = true;
            }
            fac2->Release();
            if (ok) {
                record_active_hook_flag(sf::HookFlag_DxgiNoFullscreen);
                hook_log("Hooked IDXGIFactory2::CreateSwapChainForHwnd.");
            } else {
                g_factory2VtblHooked.store(false);
            }
        } else {
            g_factory2VtblHooked.store(false);
        }
    }
}

HRESULT WINAPI Detour_CreateDXGIFactory(REFIID riid, void** ppFactory) {
    const HRESULT hr = g_origCreateDXGIFactory ? g_origCreateDXGIFactory(riid, ppFactory) : E_FAIL;
    if (SUCCEEDED(hr) && ppFactory && *ppFactory && is_active() && has_flag(sf::HookFlag_DxgiNoFullscreen)) {
        inspect_and_hook_factory(reinterpret_cast<IUnknown*>(*ppFactory));
    }
    return hr;
}

HRESULT WINAPI Detour_CreateDXGIFactory1(REFIID riid, void** ppFactory) {
    const HRESULT hr = g_origCreateDXGIFactory1 ? g_origCreateDXGIFactory1(riid, ppFactory) : E_FAIL;
    if (SUCCEEDED(hr) && ppFactory && *ppFactory && is_active() && has_flag(sf::HookFlag_DxgiNoFullscreen)) {
        inspect_and_hook_factory(reinterpret_cast<IUnknown*>(*ppFactory));
    }
    return hr;
}

HRESULT WINAPI Detour_CreateDXGIFactory2(UINT flags, REFIID riid, void** ppFactory) {
    const HRESULT hr = g_origCreateDXGIFactory2 ? g_origCreateDXGIFactory2(flags, riid, ppFactory) : E_FAIL;
    if (SUCCEEDED(hr) && ppFactory && *ppFactory && is_active() && has_flag(sf::HookFlag_DxgiNoFullscreen)) {
        inspect_and_hook_factory(reinterpret_cast<IUnknown*>(*ppFactory));
    }
    return hr;
}

bool attach_dxgi_module(HMODULE mod, bool enableImmediately) {
    if (!mod || g_dxgiExportsHooked.exchange(true)) return false;

    bool any = false;
    auto try_hook = [&](const char* name, void* detour, void** orig) {
        if (void* addr = reinterpret_cast<void*>(GetProcAddress(mod, name))) {
            if (MH_CreateHook(addr, detour, orig) == MH_OK) {
                if (enableImmediately) MH_EnableHook(addr);
                any = true;
            }
        }
    };

    try_hook("CreateDXGIFactory",  reinterpret_cast<void*>(&Detour_CreateDXGIFactory),  reinterpret_cast<void**>(&g_origCreateDXGIFactory));
    try_hook("CreateDXGIFactory1", reinterpret_cast<void*>(&Detour_CreateDXGIFactory1), reinterpret_cast<void**>(&g_origCreateDXGIFactory1));
    try_hook("CreateDXGIFactory2", reinterpret_cast<void*>(&Detour_CreateDXGIFactory2), reinterpret_cast<void**>(&g_origCreateDXGIFactory2));

    if (any) {
        record_active_hook_flag(sf::HookFlag_DxgiNoFullscreen);
        hook_log("Installed DXGI anti-exclusive-fullscreen hooks (CreateDXGIFactory/1/2).");
        return true;
    }
    g_dxgiExportsHooked.store(false);
    return false;
}

}  // namespace

bool is_dxgi_exports_hooked() {
    return g_dxgiExportsHooked.load(std::memory_order_acquire);
}

void on_module_loaded_dxgi(HMODULE mod) {
    if (has_flag(sf::HookFlag_DxgiNoFullscreen)) {
        attach_dxgi_module(mod, true);
    }
}

bool install_dxgi_hooks() {
    if (HMODULE mod = GetModuleHandleW(L"dxgi.dll")) {
        return attach_dxgi_module(mod, false);
    }
    // Se o dxgi.dll ainda não foi carregado, o observador de LoadLibraryExW em hooks_xinput.cpp confere GetModuleHandleW(dxgi.dll)
    // depois de CADA carregamento (inclusive quando ele chega como dependência do d3d11.dll) e chama on_module_loaded_dxgi()
    return true;
}

}  // namespace sf::hook
