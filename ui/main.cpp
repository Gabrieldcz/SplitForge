#include "core/diagnostics/logger.hpp"
#include "core/library/game_library.hpp"
#include "core/retrobat/retrobat_sync.hpp"
#include "core/window/window_manager.hpp"
#include "shared/utf8_util.hpp"
#include "ui/app_ui.hpp"
#include "ui/ui_logic.hpp"
#include "ui/ui_theme.hpp"
#include "ui/ui_widgets.hpp"

#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi1_3.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <shellapi.h>
#include <wincodec.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

constexpr int kAppIconResourceId = 101;

ID3D11Device*           g_pd3dDevice           = nullptr;
ID3D11DeviceContext*    g_pd3dDeviceContext    = nullptr;
IDXGISwapChain*         g_pSwapChain           = nullptr;
ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;
UINT                    g_resizeWidth          = 0;
UINT                    g_resizeHeight         = 0;
bool                    g_swapChainOccluded    = false;
bool                    g_closeRequested       = false;  // X da janela / Alt+F4: fecha em duas etapas (ver loop principal)
bool                    g_imguiDx11Ready       = false;  // Backend DX11 do ImGui iniciado (desligado/religado na perda do device)
UINT                    g_pendingDpi           = 0;      // DPI novo recebido em WM_DPICHANGED (aplicado no loop, fora do quadro)
sf::SplitForgeApp*      g_app                  = nullptr;

void create_render_target() {
    ID3D11Texture2D* pBackBuffer = nullptr;
    if (SUCCEEDED(g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer))) && pBackBuffer) {
        g_pd3dDevice->CreateRenderTargetView(pBackBuffer, nullptr, &g_mainRenderTargetView);
        pBackBuffer->Release();
    }
}

void cleanup_render_target() {
    if (g_mainRenderTargetView) {
        g_mainRenderTargetView->Release();
        g_mainRenderTargetView = nullptr;
    }
}

bool create_device_d3d(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount                        = 2;
    sd.BufferDesc.Width                   = 0;
    sd.BufferDesc.Height                  = 0;
    sd.BufferDesc.Format                  = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator   = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags                              = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage                        = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow                       = hWnd;
    sd.SampleDesc.Count                   = 1;
    sd.SampleDesc.Quality                 = 0;
    sd.Windowed                           = TRUE;
    sd.SwapEffect                         = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL featureLevel{};
    const D3D_FEATURE_LEVEL featureLevelArray[2] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    HRESULT res = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        featureLevelArray, 2, D3D11_SDK_VERSION, &sd,
        &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    if (res == DXGI_ERROR_UNSUPPORTED) {
        res = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
            featureLevelArray, 2, D3D11_SDK_VERSION, &sd,
            &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    }
    if (FAILED(res)) return false;

    create_render_target();
    return true;
}

void cleanup_device_d3d() {
    cleanup_render_target();
    if (g_pSwapChain) { g_pSwapChain->Release(); g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; }
}

// Modo de captura (desenvolvimento): copia o back buffer para a CPU e grava um PNG com o WIC.
// Serve para conferir o visual de cada tela sem a janela aparecer no monitor.
bool save_backbuffer_png(const std::wstring& path) {
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&bb))) || !bb) return false;
    D3D11_TEXTURE2D_DESC desc{};
    bb->GetDesc(&desc);
    desc.Usage          = D3D11_USAGE_STAGING;
    desc.BindFlags      = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags      = 0;
    ID3D11Texture2D* staging = nullptr;
    const bool okTex = SUCCEEDED(g_pd3dDevice->CreateTexture2D(&desc, nullptr, &staging)) && staging;
    if (okTex) g_pd3dDeviceContext->CopyResource(staging, bb);
    bb->Release();
    if (!okTex) return false;

    std::vector<uint8_t> bgra(static_cast<size_t>(desc.Width) * desc.Height * 4);
    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(g_pd3dDeviceContext->Map(staging, 0, D3D11_MAP_READ, 0, &map))) {
        staging->Release();
        return false;
    }
    for (UINT y = 0; y < desc.Height; ++y) {
        const uint8_t* src = static_cast<const uint8_t*>(map.pData) + static_cast<size_t>(y) * map.RowPitch;
        uint8_t* dst = bgra.data() + static_cast<size_t>(y) * desc.Width * 4;
        for (UINT x = 0; x < desc.Width; ++x) {
            dst[x * 4 + 0] = src[x * 4 + 2];
            dst[x * 4 + 1] = src[x * 4 + 1];
            dst[x * 4 + 2] = src[x * 4 + 0];
            dst[x * 4 + 3] = 255;
        }
    }
    g_pd3dDeviceContext->Unmap(staging, 0);
    staging->Release();

    bool ok = false;
    IWICImagingFactory* fac = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac))) &&
        SUCCEEDED(fac->CreateStream(&stream)) &&
        SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
        SUCCEEDED(fac->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
        SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
        SUCCEEDED(frame->SetSize(desc.Width, desc.Height))) {
        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
        ok = SUCCEEDED(frame->SetPixelFormat(&fmt)) &&
             SUCCEEDED(frame->WritePixels(desc.Height, desc.Width * 4, static_cast<UINT>(bgra.size()), bgra.data())) &&
             SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
    }
    if (frame) frame->Release();
    if (enc) enc->Release();
    if (stream) stream->Release();
    if (fac) fac->Release();
    return ok;
}

// Devolve ao Windows na hora a memória de staging da GPU e as páginas de RAM sem uso quando o SplitForge é minimizado (PCs fracos!)
void trim_gpu_and_ram_memory() {
    if (g_pd3dDeviceContext) {
        g_pd3dDeviceContext->ClearState();
        g_pd3dDeviceContext->Flush();
    }
    if (g_pd3dDevice) {
        IDXGIDevice3* dxgiDev3 = nullptr;
        if (SUCCEEDED(g_pd3dDevice->QueryInterface(__uuidof(IDXGIDevice3), reinterpret_cast<void**>(&dxgiDev3))) && dxgiDev3) {
            dxgiDev3->Trim();
            dxgiDev3->Release();
        }
    }
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

// Tema SplitForge 2: grafite em camadas, uma cor de destaque (cobre da marca), cantos arredondados e bordas finas.
// As cores vêm de ui_theme.hpp, as mesmas usadas pelos componentes desenhados à mão.
void apply_launcher_theme() {
    namespace th = sf::theme;
    ImGui::StyleColorsDark();
    ImGuiStyle& st        = ImGui::GetStyle();
    st.WindowRounding     = 0.0f;
    st.ChildRounding      = 12.0f;
    st.FrameRounding      = 8.0f;
    st.PopupRounding      = 10.0f;
    st.GrabRounding       = 6.0f;
    st.TabRounding        = 6.0f;
    st.ScrollbarRounding  = 8.0f;
    st.ScrollbarSize      = 10.0f;
    st.WindowBorderSize   = 0.0f;
    st.ChildBorderSize    = 1.0f;
    st.FrameBorderSize    = 1.0f;
    st.PopupBorderSize    = 1.0f;
    st.WindowPadding      = ImVec2(0.0f, 0.0f);
    st.FramePadding       = ImVec2(12.0f, 8.0f);
    st.ItemSpacing        = ImVec2(10.0f, 10.0f);
    st.ItemInnerSpacing   = ImVec2(8.0f, 6.0f);
    st.IndentSpacing      = 18.0f;
    st.SeparatorTextBorderSize = 1.0f;
    st.SelectableTextAlign = ImVec2(0.0f, 0.5f);

    auto& c = st.Colors;
    c[ImGuiCol_Text]                 = th::vec(th::kText);
    c[ImGuiCol_TextDisabled]         = th::vec(th::kText2);
    c[ImGuiCol_WindowBg]             = th::vec(th::kBg0);
    c[ImGuiCol_ChildBg]              = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);  // painéis transparentes; cartões definem a própria cor
    c[ImGuiCol_PopupBg]              = th::vec(0x17191F, 0.99f);
    c[ImGuiCol_Border]               = th::vec(th::kBorder);
    c[ImGuiCol_BorderShadow]         = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_FrameBg]              = th::vec(th::kSurface2);
    c[ImGuiCol_FrameBgHovered]       = th::vec(0x20232B);
    c[ImGuiCol_FrameBgActive]        = th::vec(th::kSurface3);
    c[ImGuiCol_CheckMark]            = th::vec(th::kAccent);
    c[ImGuiCol_SliderGrab]           = th::vec(th::kAccent, 0.9f);
    c[ImGuiCol_SliderGrabActive]     = th::vec(th::kAccentHover);
    c[ImGuiCol_Button]               = th::vec(th::kSurface2);
    c[ImGuiCol_ButtonHovered]        = th::vec(th::kSurface3);
    c[ImGuiCol_ButtonActive]         = th::vec(0x2B2F38);
    c[ImGuiCol_Header]               = th::vec(th::kSurface3);
    c[ImGuiCol_HeaderHovered]        = th::vec(0x262A33);
    c[ImGuiCol_HeaderActive]         = th::vec(0x2B2F38);
    c[ImGuiCol_Separator]            = th::vec(th::kBorder);
    c[ImGuiCol_SeparatorHovered]     = th::vec(th::kBorder2);
    c[ImGuiCol_SeparatorActive]      = th::vec(th::kAccent);
    c[ImGuiCol_ScrollbarBg]          = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_ScrollbarGrab]        = th::vec(0x2A2E37, 0.9f);
    c[ImGuiCol_ScrollbarGrabHovered] = th::vec(0x3A3F4A);
    c[ImGuiCol_ScrollbarGrabActive]  = th::vec(th::kAccent, 0.9f);
    c[ImGuiCol_TableHeaderBg]        = th::vec(th::kSurface2);
    c[ImGuiCol_TableBorderStrong]    = th::vec(th::kBorder2);
    c[ImGuiCol_TableBorderLight]     = th::vec(th::kBorder);
    c[ImGuiCol_TableRowBg]           = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_TableRowBgAlt]        = th::vec(0xFFFFFF, 0.02f);
    c[ImGuiCol_TextSelectedBg]       = th::vec(th::kAccent, 0.35f);
    c[ImGuiCol_NavCursor]            = th::vec(th::kAccent, 0.8f);
    c[ImGuiCol_ModalWindowDimBg]     = th::vec(0x000000, 0.55f);
    c[ImGuiCol_Tab]                  = th::vec(th::kSurface);
    c[ImGuiCol_TabHovered]           = th::vec(th::kSurface3);
    c[ImGuiCol_TabSelected]          = th::vec(th::kSurface2);
}

// Monta o atlas de fontes e o estilo para a escala dada. Usada na abertura e quando o DPI ou a preferência de
// tamanho mudam. Deve ser chamada fora de NewFrame/Render; depois, o backend DX11 precisa recriar a textura das fontes.
// Texto em Segoe UI (Semibold nos títulos) com os ícones do próprio Windows (Segoe Fluent Icons no 11,
// Segoe MDL2 Assets no 10) mesclados em cada tamanho.
sf::UiFonts build_fonts_and_style(float uiScale) {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();

    sf::UiFonts fonts{};
    ImFontConfig fontCfg{};
    fontCfg.OversampleH = 2;
    fontCfg.OversampleV = 1;  // Reduz pela metade a VRAM do atlas de fontes e o tempo de rasterização na inicialização em GPUs fracas, continuando bem nítido
    fontCfg.PixelSnapH  = true;
    static const ImWchar kPtBrGlyphRanges[] = {
        0x0020, 0x00FF,  // Latim Básico + Suplemento Latin-1 (acentos do PT-BR: á à â ã é ê í ó ô õ ú ç ...)
        0x2013, 0x2026,  // Travessão meia-risca/risca, aspas curvas, marcadores (•), reticências (…)
        0x2190, 0x2193,  // Setas
        0,
    };

    const wchar_t* iconFileW = L"C:\\Windows\\Fonts\\SegoeIcons.ttf";
    const char*    iconFile  = "C:\\Windows\\Fonts\\SegoeIcons.ttf";
    if (GetFileAttributesW(iconFileW) == INVALID_FILE_ATTRIBUTES) {
        iconFileW = L"C:\\Windows\\Fonts\\segmdl2.ttf";
        iconFile  = "C:\\Windows\\Fonts\\segmdl2.ttf";
    }
    const bool haveIcons = GetFileAttributesW(iconFileW) != INVALID_FILE_ATTRIBUTES;

    auto add_font = [&](const char* file, const wchar_t* fileW, float px) -> ImFont* {
        if (GetFileAttributesW(fileW) == INVALID_FILE_ATTRIBUTES) return nullptr;
        ImFont* f = io.Fonts->AddFontFromFileTTF(file, std::round(px * uiScale), &fontCfg, kPtBrGlyphRanges);
        if (f && haveIcons) {
            // Ícones um pouco menores que o texto e alinhados pela linha de base do texto
            ImFontConfig ic{};
            ic.MergeMode        = true;
            ic.PixelSnapH       = true;
            ic.OversampleH      = 2;
            ic.OversampleV      = 1;
            ic.GlyphMinAdvanceX = std::round(px * 0.95f * uiScale);
            ic.GlyphOffset      = ImVec2(0.0f, std::round(px * 0.22f * uiScale));
            io.Fonts->AddFontFromFileTTF(iconFile, std::round(px * 0.92f * uiScale), &ic, sf::theme::kIconRanges);
        }
        return f;
    };

    fonts.regular = add_font("C:\\Windows\\Fonts\\segoeui.ttf", L"C:\\Windows\\Fonts\\segoeui.ttf", 16.0f);
    fonts.small   = add_font("C:\\Windows\\Fonts\\segoeui.ttf", L"C:\\Windows\\Fonts\\segoeui.ttf", 13.5f);
    const char*    semi  = "C:\\Windows\\Fonts\\seguisb.ttf";
    const wchar_t* semiW = L"C:\\Windows\\Fonts\\seguisb.ttf";
    if (GetFileAttributesW(semiW) == INVALID_FILE_ATTRIBUTES) {
        semi  = "C:\\Windows\\Fonts\\segoeuib.ttf";
        semiW = L"C:\\Windows\\Fonts\\segoeuib.ttf";
    }
    fonts.bold    = add_font(semi, semiW, 16.0f);
    fonts.heading = add_font(semi, semiW, 20.0f);
    fonts.title   = add_font(semi, semiW, 28.0f);
    if (io.Fonts->Fonts.empty()) {
        // Sem Segoe UI (Windows muito enxuto): usa a fonte embutida do ImGui para nunca ficar sem atlas
        ImFontConfig defCfg{};
        defCfg.SizePixels = std::round(13.0f * uiScale);
        fonts.regular = io.Fonts->AddFontDefault(&defCfg);
    }

    // Estilo sempre recalculado a partir do tema base, para a escala não acumular
    apply_launcher_theme();
    ImGui::GetStyle().ScaleAllSizes(uiScale);
    sf::ui::SetScale(uiScale);
    return fonts;
}

// Largura da área de trabalho do monitor onde a janela está (para a escala automática)
int monitor_work_width_for(HWND hwnd) {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
        return static_cast<int>(mi.rcWork.right - mi.rcWork.left);
    }
    RECT workArea{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    return static_cast<int>(workArea.right - workArea.left);
}

LRESULT WINAPI wnd_proc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    // Janela sem a barra de título do Windows: a área do cliente começa no topo da janela e o próprio app
    // desenha a barra (marca, abas e botões). A moldura continua existindo (invisível nos lados e embaixo),
    // então sombra, cantos arredondados do Windows 11, encaixe nas bordas e redimensionar seguem nativos.
    if (msg == WM_NCCALCSIZE && wParam == TRUE) {
        auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
        const LONG topBefore = params->rgrc[0].top;
        const LONG leftBefore = params->rgrc[0].left;
        DefWindowProcW(hWnd, msg, wParam, lParam);
        // Maximizada, a janela passa da tela pela espessura da moldura: desconta para o topo não ficar cortado
        params->rgrc[0].top = topBefore + (IsZoomed(hWnd) ? (params->rgrc[0].left - leftBefore) : 0);
        return 0;
    }
    if (msg == WM_NCHITTEST) {
        const LRESULT hit = DefWindowProcW(hWnd, msg, wParam, lParam);
        if (hit != HTCLIENT) return hit;  // bordas laterais e de baixo
        POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
        ScreenToClient(hWnd, &pt);
        RECT rc{};
        GetClientRect(hWnd, &rc);
        // Borda de cima (não existe mais moldura ali): os primeiros pixels redimensionam
        const UINT dpi = GetDpiForWindow(hWnd);
        const int border = MulDiv(GetSystemMetricsForDpi(SM_CYSIZEFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi), 1, 2);
        if (!IsZoomed(hWnd) && pt.y < border) {
            if (pt.x < border * 2) return HTTOPLEFT;
            if (pt.x >= rc.right - border * 2) return HTTOPRIGHT;
            return HTTOP;
        }
        if (g_app && g_app->is_caption_at(pt.x, pt.y)) return HTCAPTION;
        return HTCLIENT;
    }

    if (g_app) {
        switch (msg) {
            case WM_MOUSEMOVE:
            case WM_LBUTTONDOWN:
            case WM_LBUTTONUP:
            case WM_RBUTTONDOWN:
            case WM_RBUTTONUP:
            case WM_MBUTTONDOWN:
            case WM_MOUSEWHEEL:
            case WM_KEYDOWN:
            case WM_KEYUP:
            case WM_CHAR:
            case WM_ACTIVATE:
            case WM_SETFOCUS:
                g_app->on_user_activity();
                break;
            default:
                break;
        }
    }

    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return true;

    switch (msg) {
        case WM_HOTKEY:
            if (g_app) {
                g_app->on_user_activity();
                g_app->on_hotkey(static_cast<int>(wParam));
            }
            return 0;
        case WM_INPUT:
            if (g_app) g_app->on_raw_input(lParam);
            // A documentação pede o DefWindowProc no WM_INPUT para o sistema liberar os dados da entrada
            return ::DefWindowProcW(hWnd, msg, wParam, lParam);
        case WM_SIZE:
            if (wParam == SIZE_MINIMIZED) {
                if (g_app) g_app->on_window_minimized(true);
                trim_gpu_and_ram_memory();
                return 0;
            }
            if (g_app) g_app->on_window_minimized(false);
            g_resizeWidth  = static_cast<UINT>(LOWORD(lParam));
            g_resizeHeight = static_cast<UINT>(HIWORD(lParam));
            return 0;
        case WM_SYSCOMMAND:
            if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
            break;
        case WM_DPICHANGED: {
            // Janela foi para um monitor com outro DPI: usa o tamanho/posição sugeridos pelo Windows e
            // pede para o loop reconstruir fontes e escala (não dá para fazer isso no meio de um quadro).
            const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
            if (suggested) {
                SetWindowPos(hWnd, nullptr, suggested->left, suggested->top,
                             suggested->right - suggested->left, suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            g_pendingDpi = HIWORD(wParam);
            return 0;
        }
        case WM_CLOSE:
            // Não destrói a janela na hora: o loop principal encerra as conexões de rede em segundo plano
            // mostrando "Fechando conexões..." e só depois destrói a janela.
            g_closeRequested = true;
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    sf::WindowManager::enable_dpi_awareness();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // Lê as flags opcionais de integração do RetroBat na CLI ANTES de criar qualquer janela ou dispositivo D3D11!
    sf::RetroBatLaunchRequest retrobatReq{};
    {
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (argv) {
            std::wstring syncRoot;
            std::wstring installRoot;
            std::wstring launchRom;
            std::string  launchMode = "quick";
            bool         notifyEs   = false;

            for (int i = 1; i < argc; ++i) {
                const std::wstring arg = argv[i];
                if (arg == L"--retrobat-sync" && i + 1 < argc) {
                    syncRoot = argv[++i];
                } else if (arg == L"--retrobat-install" && i + 1 < argc) {
                    installRoot = argv[++i];
                } else if (arg == L"--retrobat-launch" && i + 1 < argc) {
                    launchRom = argv[++i];
                } else if (arg == L"--mode" && i + 1 < argc) {
                    launchMode = sf::wide_to_utf8(argv[++i]);
                } else if (arg == L"--notify-es") {
                    notifyEs = true;
                }
            }
            LocalFree(argv);

            auto load_host_settings = []() {
                sf::GameLibrary lib;
                sf::AppSettings st;
                lib.load_settings(sf::Logger::default_app_data_root() / L"settings.json", st);
                return st;
            };

            // --retrobat-sync <root> sem interface: varre o PC Windows conectado e sai em ~150ms (ZERO janela, ZERO GPU!)
            if (!syncRoot.empty()) {
                sf::Logger::instance().init(sf::Logger::default_app_data_root() / L"logs");
                const auto st  = load_host_settings();
                const auto rep = sf::RetroBatSync::sync_drive(syncRoot, st, notifyEs);
                CoUninitialize();
                return rep.ok ? 0 : 1;
            }

            // --retrobat-install <root> sem interface: instala o runtime portátil, es_systems_splitforge.cfg, scripts, arte e sincroniza!
            if (!installRoot.empty()) {
                sf::Logger::instance().init(sf::Logger::default_app_data_root() / L"logs");
                wchar_t selfBuf[MAX_PATH * 2]{};
                GetModuleFileNameW(nullptr, selfBuf, MAX_PATH * 2);
                const auto binDir = std::filesystem::path(selfBuf).parent_path();
                const auto st     = load_host_settings();
                const auto rep    = sf::RetroBatSync::install_integration(installRoot, binDir, st, notifyEs);
                CoUninitialize();
                return rep.ok ? 0 : 1;
            }

            if (!launchRom.empty()) {
                sf::RetroBatGameEntry ent{};
                if (sf::RetroBatSync::load_entry_file(launchRom, ent)) {
                    if (ent.action == "sync") {
                        sf::Logger::instance().init(sf::Logger::default_app_data_root() / L"logs");
                        const auto st = load_host_settings();
                        std::filesystem::path rbRoot = ent.retrobatRoot;
                        if (rbRoot.empty()) {
                            const auto found = sf::RetroBatSync::find_connected_retrobat_roots();
                            if (!found.empty()) rbRoot = found.front();
                        }
                        const auto rep = sf::RetroBatSync::sync_drive(rbRoot, st, /*notifyEs=*/true);
                        CoUninitialize();
                        return rep.ok ? 0 : 1;
                    }
                    retrobatReq.active = true;
                    retrobatReq.entry  = std::move(ent);
                    retrobatReq.mode   = launchMode.empty() ? "quick" : launchMode;
                }
            }
        }
    }

    // Pincel de fundo escuro igual a #111317 para o Windows NUNCA piscar uma área cliente branca na inicialização!
    HBRUSH darkBrush = CreateSolidBrush(RGB(11, 12, 15));
    HICON  iconBig   = LoadIconW(hInstance, MAKEINTRESOURCEW(kAppIconResourceId));
    HICON  iconSmall = reinterpret_cast<HICON>(
        LoadImageW(hInstance, MAKEINTRESOURCEW(kAppIconResourceId), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR));

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_CLASSDC;
    wc.lpfnWndProc   = wnd_proc;
    wc.hInstance     = hInstance;
    wc.hIcon         = iconBig;
    wc.hIconSm       = iconSmall ? iconSmall : iconBig;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = darkBrush;
    wc.lpszClassName = L"SplitForgeMainWindow";
    RegisterClassExW(&wc);

    // Tamanho inicial de janela generoso e confortável (~80% da área de trabalho do monitor, centralizada)
    RECT workArea{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    const int workW = static_cast<int>(workArea.right - workArea.left);
    const int workH = static_cast<int>(workArea.bottom - workArea.top);
    const int desiredW = std::clamp(static_cast<int>(workW * 0.78f), 1240, 1880);
    const int desiredH = std::clamp(static_cast<int>(workH * 0.80f), 760, 1100);
    const int winW = std::min(desiredW, std::max(800, workW - 48));
    const int winH = std::min(desiredH, std::max(600, workH - 48));
    const int winX = workArea.left + (workW - winW) / 2;
    const int winY = workArea.top + (workH - winH) / 2;

    HWND hwnd = CreateWindowW(
        wc.lpszClassName, L"SplitForge",
        WS_OVERLAPPEDWINDOW, winX, winY, winW, winH,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        DeleteObject(darkBrush);
        return 1;
    }

    // Moldura escura (menus do sistema e bordas) e contorno fino discreto do Windows 11; a barra de título
    // é desenhada pelo próprio app (ver WM_NCCALCSIZE/WM_NCHITTEST no wnd_proc)
    BOOL darkMode = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &darkMode, sizeof(darkMode));
    COLORREF borderCol = RGB(42, 45, 53);
    DwmSetWindowAttribute(hwnd, 34 /* DWMWA_BORDER_COLOR */, &borderCol, sizeof(borderCol));
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);

    if (!create_device_d3d(hwnd)) {
        cleanup_device_d3d();
        DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        DeleteObject(darkBrush);
        return 2;
    }

    // Leitura rápida da preferência opcional de escala da UI do usuário antes de montar um atlas de fontes nítido
    int savedUiScalePct = 0;
    {
        sf::GameLibrary quickLib;
        sf::AppSettings quickSet;
        if (quickLib.load_settings(sf::Logger::default_app_data_root() / L"settings.json", quickSet)) {
            savedUiScalePct = quickSet.uiScalePercent;
        }
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;

    // Mesmo limite de escala para fontes, estilo e medidas do app (ui_logic::kMinUiScale..kMaxUiScale)
    int   uiScalePct = savedUiScalePct;
    float uiScale    = sf::ui_logic::compute_ui_scale(ImGui_ImplWin32_GetDpiScaleForHwnd(hwnd), uiScalePct,
                                                      monitor_work_width_for(hwnd));
    sf::UiFonts fonts = build_fonts_and_style(uiScale);

    ImGui_ImplWin32_Init(hwnd);
    g_imguiDx11Ready = ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    // Inicialização rápida sem bloqueio (~10 ms): começa na hora a varredura de biblioteca/dispositivos em segundo plano, com cache
    sf::SplitForgeApp app;
    g_app = &app;
    app.init(hwnd, g_pd3dDevice, fonts, uiScale, retrobatReq);

    // Modo de captura (desenvolvimento): SPLITFORGE_CAPTURE_DIR=<pasta> desenha cada tela com a janela escondida,
    // salva um PNG por tela e fecha. SPLITFORGE_CAPTURE_SIZE=LxA define o tamanho (padrão 1600x940).
    std::wstring captureDir;
    std::wstring capturePending;
    int captureStep = -1, captureFrames = 0;
    {
        wchar_t buf[1024]{};
        if (GetEnvironmentVariableW(L"SPLITFORGE_CAPTURE_DIR", buf, 1024) > 0) {
            captureDir = buf;
            int cw = 1600, ch = 940;
            wchar_t sz[64]{};
            if (GetEnvironmentVariableW(L"SPLITFORGE_CAPTURE_SIZE", sz, 64) > 0) swscanf_s(sz, L"%dx%d", &cw, &ch);
            // Ajusta o tamanho da janela até a área do cliente ficar exatamente LxA
            SetWindowPos(hwnd, nullptr, -20000, 0, cw, ch, SWP_NOZORDER | SWP_NOACTIVATE);
            RECT cr{};
            GetClientRect(hwnd, &cr);
            SetWindowPos(hwnd, nullptr, -20000, 0, cw + (cw - cr.right), ch + (ch - cr.bottom), SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    auto render_one_frame = [&](UINT syncInterval) -> HRESULT {
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        app.render_frame();

        ImGui::Render();
        if (!g_mainRenderTargetView) {
            // ResizeBuffers/CreateRenderTargetView falharam (ex.: driver reiniciado no meio de um redimensionamento):
            // desenhar com a RTV nula derrubaria o app. Tenta de novo e, se não der, cai na recriação do device.
            create_render_target();
            if (!g_mainRenderTargetView) return DXGI_ERROR_DEVICE_RESET;
        }
        const float clearColor[4] = {0.043f, 0.047f, 0.059f, 1.0f};
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clearColor);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        if (!capturePending.empty()) {
            save_backbuffer_png(capturePending);
            capturePending.clear();
        }
        const HRESULT presentHr = g_pSwapChain->Present(syncInterval, 0);
        if (g_app) g_app->end_frame();
        return presentHr;
    };

    // Apresenta o Frame #1 (tela de carregamento escura do SplitForge) ANTES de mostrar a janela -> ZERO flash branco!
    render_one_frame(0);
    if (captureDir.empty()) ShowWindow(hwnd, SW_SHOWDEFAULT);
    UpdateWindow(hwnd);
    if (retrobatReq.active) {
        SetForegroundWindow(hwnd);
    }

    bool done = false;
    bool didMinimizeTrim = false;
    bool closing = false;
    uint64_t lastRenderedSignature = 0;
    uint64_t closeDeadline = 0;  // Tempo máximo mostrando o fechamento antes de esconder a janela (app.close_wait_ms())
    while (!done) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;

        // Fechamento em duas etapas: pede para a rede encerrar em segundo plano e continua desenhando a janela
        if (!closing && (g_closeRequested || app.wants_exit())) {
            closing = true;
            app.begin_close();
            closeDeadline = GetTickCount64() + app.close_wait_ms();
        }
        if (closing && (app.close_ready() || GetTickCount64() >= closeDeadline)) break;

        if (!captureDir.empty()) {
            // Captura: sem economia de energia nem teste de janela encoberta; troca de tela a cada 40 quadros
            if (g_resizeWidth != 0 && g_resizeHeight != 0) {
                cleanup_render_target();
                g_pSwapChain->ResizeBuffers(0, g_resizeWidth, g_resizeHeight, DXGI_FORMAT_UNKNOWN, 0);
                g_resizeWidth = g_resizeHeight = 0;
                create_render_target();
            }
            bool advance = false;
            if (app.capture_ready() && ++captureFrames >= 40) {
                // a tela atual já foi desenhada por 40 quadros: fotografa neste e passa para a próxima depois
                captureFrames = 0;
                const char* name = captureStep >= 0 ? app.capture_select(captureStep) : nullptr;
                if (name) capturePending = captureDir + L"\\" + sf::utf8_to_wide(name) + L".png";
                advance = true;
            }
            render_one_frame(0);
            if (advance && !app.capture_select(++captureStep) && captureStep > 0) g_closeRequested = true;
            Sleep(8);
            continue;
        }

        // GPU realmente dormindo em 0% quando minimizado ou totalmente encoberto (essencial em PCs fracos com 2-4 jogos rodando!)
        const bool isMinimized = (IsIconic(hwnd) != FALSE);
        const bool isOccluded  = g_swapChainOccluded &&
                                 (g_pSwapChain->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED);
        if (isMinimized || isOccluded) {
            if (isMinimized && !didMinimizeTrim) {
                app.on_window_minimized(true);
                app.end_frame();  // entre quadros: pode soltar de fato as texturas tiradas do cache
                trim_gpu_and_ram_memory();
                didMinimizeTrim = true;
            }
            app.poll_background_tasks();
            app.tick_background_session();
            if (app.wants_exit() && !closing) continue;  // Entra no fechamento em duas etapas no topo do loop
            const DWORD waitMs = (closing || app.is_session_running()) ? 100u : 800u;
            MsgWaitForMultipleObjects(0, nullptr, FALSE, waitMs, QS_ALLINPUT);
            continue;
        }
        didMinimizeTrim     = false;
        g_swapChainOccluded = false;

        // DPI do monitor mudou ou o usuário trocou o tamanho da interface: reconstrói fontes, estilo e escala
        int newPct = uiScalePct;
        const bool pctChanged = app.consume_ui_scale_change(&newPct);
        if (g_pendingDpi != 0 || pctChanged) {
            g_pendingDpi = 0;
            uiScalePct   = newPct;
            const float newScale = sf::ui_logic::compute_ui_scale(ImGui_ImplWin32_GetDpiScaleForHwnd(hwnd), uiScalePct,
                                                                  monitor_work_width_for(hwnd));
            if (std::fabs(newScale - uiScale) > 0.001f) {
                uiScale = newScale;
                fonts   = build_fonts_and_style(uiScale);
                if (g_imguiDx11Ready) ImGui_ImplDX11_InvalidateDeviceObjects();  // Recria a textura do atlas no próximo NewFrame
                app.on_ui_scale_changed(fonts, uiScale);
            }
        }

        if (g_resizeWidth != 0 && g_resizeHeight != 0) {
            cleanup_render_target();
            g_pSwapChain->ResizeBuffers(0, g_resizeWidth, g_resizeHeight, DXGI_FORMAT_UNKNOWN, 0);
            g_resizeWidth = g_resizeHeight = 0;
            create_render_target();
        }

        const bool lowPowerIdle = app.is_low_power_mode() && !app.needs_active_rendering();
        if (lowPowerIdle) {
            app.poll_background_tasks();
            app.tick_background_session();
            if (app.wants_exit() && !closing) continue;
            // Acorda instantaneamente (<1 ms) com QUALQUER evento de mouse/tecla/janela/hotkey
            const DWORD wr = MsgWaitForMultipleObjects(0, nullptr, FALSE, 220u, QS_ALLINPUT);
            if (wr == WAIT_OBJECT_0) {
                continue;  // Processa a mensagem de entrada que chegou logo antes de renderizar!
            }
            // Estourou o tempo sem eventos: só desenha se algo visível mudou (resultado aplicado, toast,
            // controle conectado) ou se há atividade ao vivo (sessão, rede, progresso). Parado = 0 quadros.
            if (!sf::ui_logic::should_render_on_idle_timeout(app.has_live_activity(), lastRenderedSignature,
                                                             app.idle_signature())) {
                continue;
            }
        }

        const HRESULT hr = render_one_frame(lowPowerIdle ? 0 : 1);
        lastRenderedSignature = app.idle_signature();
        if (hr == DXGI_STATUS_OCCLUDED) {
            g_swapChainOccluded = true;
        } else if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            // Driver reiniciado (TDR): solta tudo que pertence ao device antigo (texturas do app e objetos do
            // backend DX11 do ImGui, inclusive a textura do atlas de fontes) antes de destruí-lo, e recria no novo.
            sf::Logger::instance().warn("App", "Dispositivo D3D11 perdido (TDR); recriando.");
            app.on_device_lost();
            if (g_imguiDx11Ready) {
                ImGui_ImplDX11_Shutdown();
                g_imguiDx11Ready = false;
            }
            cleanup_device_d3d();
            if (!create_device_d3d(hwnd)) break;
            g_imguiDx11Ready = ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);
            if (!g_imguiDx11Ready) break;
            app.on_device_reset(g_pd3dDevice);
        }

        if (!lowPowerIdle && GetForegroundWindow() != hwnd) {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 30u, QS_ALLINPUT);
        }
    }

    // Se a sessão ou a rede não terminaram de fechar no tempo limite, esconde a janela antes de esperar no shutdown():
    // assim o usuário nunca vê uma janela travada.
    if (!app.close_ready()) {
        ShowWindow(hwnd, SW_HIDE);
    }
    app.shutdown();
    g_app = nullptr;

    if (g_imguiDx11Ready) ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    cleanup_device_d3d();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    DeleteObject(darkBrush);
    CoUninitialize();
    return 0;
}
