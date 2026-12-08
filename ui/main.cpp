#include "core/diagnostics/logger.hpp"
#include "core/library/game_library.hpp"
#include "core/retrobat/retrobat_sync.hpp"
#include "core/window/window_manager.hpp"
#include "shared/utf8_util.hpp"
#include "ui/app_ui.hpp"
#include "ui/ui_logic.hpp"

#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi1_3.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <shellapi.h>
#include <windows.h>

#include <algorithm>
#include <cmath>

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

// Tema de launcher desktop sóbrio e autêntico (grafite neutro do Steam Desktop + Playnite + GOG Galaxy + cobre forjado)
void apply_launcher_theme() {
    ImGui::StyleColorsDark();
    ImGuiStyle& st        = ImGui::GetStyle();
    st.WindowRounding     = 0.0f;
    st.ChildRounding      = 6.0f;
    st.FrameRounding      = 5.0f;
    st.PopupRounding      = 6.0f;
    st.GrabRounding       = 4.0f;
    st.TabRounding        = 4.0f;
    st.ScrollbarRounding  = 6.0f;
    st.ScrollbarSize      = 10.0f;
    st.WindowBorderSize   = 0.0f;
    st.ChildBorderSize    = 1.0f;
    st.FrameBorderSize    = 1.0f;
    st.PopupBorderSize    = 1.0f;
    st.WindowPadding      = ImVec2(0.0f, 0.0f);
    st.FramePadding       = ImVec2(11.0f, 7.0f);
    st.ItemSpacing        = ImVec2(9.0f, 9.0f);
    st.IndentSpacing      = 16.0f;

    auto& c = st.Colors;
    c[ImGuiCol_Text]                 = ImVec4(0.922f, 0.933f, 0.949f, 1.00f);  // #EBEEF2
    c[ImGuiCol_TextDisabled]         = ImVec4(0.553f, 0.588f, 0.647f, 1.00f);  // #8D96A5
    c[ImGuiCol_WindowBg]             = ImVec4(0.067f, 0.075f, 0.090f, 1.00f);  // #111317
    c[ImGuiCol_ChildBg]              = ImVec4(0.094f, 0.106f, 0.129f, 1.00f);  // #181B21
    c[ImGuiCol_PopupBg]              = ImVec4(0.114f, 0.129f, 0.157f, 0.98f);  // #1D2128
    c[ImGuiCol_Border]               = ImVec4(0.173f, 0.196f, 0.239f, 0.90f);  // #2C323D
    c[ImGuiCol_BorderShadow]         = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    c[ImGuiCol_FrameBg]              = ImVec4(0.125f, 0.141f, 0.173f, 1.00f);  // #20242C
    c[ImGuiCol_FrameBgHovered]       = ImVec4(0.161f, 0.184f, 0.224f, 1.00f);
    c[ImGuiCol_FrameBgActive]        = ImVec4(0.192f, 0.220f, 0.267f, 1.00f);
    c[ImGuiCol_CheckMark]            = ImVec4(0.894f, 0.482f, 0.180f, 1.00f);  // Cobre forjado #E47B2E
    c[ImGuiCol_SliderGrab]           = ImVec4(0.894f, 0.482f, 0.180f, 0.90f);
    c[ImGuiCol_SliderGrabActive]     = ImVec4(0.945f, 0.561f, 0.263f, 1.00f);
    c[ImGuiCol_Button]               = ImVec4(0.149f, 0.169f, 0.208f, 1.00f);  // Grafite neutro
    c[ImGuiCol_ButtonHovered]        = ImVec4(0.200f, 0.227f, 0.278f, 1.00f);
    c[ImGuiCol_ButtonActive]         = ImVec4(0.239f, 0.271f, 0.329f, 1.00f);
    c[ImGuiCol_Header]               = ImVec4(0.169f, 0.196f, 0.243f, 1.00f);
    c[ImGuiCol_HeaderHovered]        = ImVec4(0.212f, 0.243f, 0.298f, 1.00f);
    c[ImGuiCol_HeaderActive]         = ImVec4(0.251f, 0.286f, 0.353f, 1.00f);
    c[ImGuiCol_Separator]            = ImVec4(0.169f, 0.192f, 0.235f, 1.00f);
    c[ImGuiCol_ScrollbarBg]          = ImVec4(0.067f, 0.075f, 0.090f, 0.40f);
    c[ImGuiCol_ScrollbarGrab]        = ImVec4(0.22f, 0.25f, 0.30f, 0.85f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.30f, 0.34f, 0.41f, 0.95f);
    c[ImGuiCol_ScrollbarGrabActive]  = ImVec4(0.894f, 0.482f, 0.180f, 0.90f);
    c[ImGuiCol_TableHeaderBg]        = ImVec4(0.118f, 0.133f, 0.165f, 1.00f);
    c[ImGuiCol_TableRowBgAlt]        = ImVec4(0.082f, 0.094f, 0.114f, 0.55f);
}

// Monta o atlas de fontes e o estilo para a escala dada. Usada na abertura e quando o DPI ou a preferência de
// tamanho mudam (o processo é Per-Monitor-V2: ao arrastar a janela para outro monitor, o DPI muda).
// Deve ser chamada fora de NewFrame/Render; depois, o backend DX11 precisa recriar a textura das fontes.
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
        0,
    };
    if (GetFileAttributesW(L"C:\\Windows\\Fonts\\segoeui.ttf") != INVALID_FILE_ATTRIBUTES) {
        fonts.regular = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", std::round(17.5f * uiScale), &fontCfg, kPtBrGlyphRanges);
        fonts.small   = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", std::round(15.0f * uiScale), &fontCfg, kPtBrGlyphRanges);
    }
    if (GetFileAttributesW(L"C:\\Windows\\Fonts\\segoeuib.ttf") != INVALID_FILE_ATTRIBUTES) {
        fonts.bold    = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeuib.ttf", std::round(17.5f * uiScale), &fontCfg, kPtBrGlyphRanges);
        fonts.heading = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeuib.ttf", std::round(21.5f * uiScale), &fontCfg, kPtBrGlyphRanges);
        fonts.title   = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeuib.ttf", std::round(30.0f * uiScale), &fontCfg, kPtBrGlyphRanges);
    }
    if (io.Fonts->Fonts.empty()) {
        // Sem Segoe UI (Windows muito enxuto): usa a fonte embutida do ImGui para nunca ficar sem atlas
        ImFontConfig defCfg{};
        defCfg.SizePixels = std::round(13.0f * uiScale);
        fonts.regular = io.Fonts->AddFontDefault(&defCfg);
    }

    // Estilo sempre recalculado a partir do tema base, para a escala não acumular
    apply_launcher_theme();
    ImGui::GetStyle().ScaleAllSizes(uiScale);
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
            return 0;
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
    HBRUSH darkBrush = CreateSolidBrush(RGB(17, 19, 23));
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

    // Barra de título escura do Windows 11 + cor de legenda escura combinando com #111317
    BOOL darkMode = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &darkMode, sizeof(darkMode));
    COLORREF captionCol = RGB(22, 25, 31);
    DwmSetWindowAttribute(hwnd, 35 /* DWMWA_CAPTION_COLOR */, &captionCol, sizeof(captionCol));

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
        const float clearColor[4] = {0.067f, 0.075f, 0.090f, 1.0f};
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clearColor);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        return g_pSwapChain->Present(syncInterval, 0);
    };

    // Apresenta o Frame #1 (tela de carregamento escura do SplitForge) ANTES de mostrar a janela -> ZERO flash branco!
    render_one_frame(0);
    ShowWindow(hwnd, SW_SHOWDEFAULT);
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

        // GPU realmente dormindo em 0% quando minimizado ou totalmente encoberto (essencial em PCs fracos com 2-4 jogos rodando!)
        const bool isMinimized = (IsIconic(hwnd) != FALSE);
        const bool isOccluded  = g_swapChainOccluded &&
                                 (g_pSwapChain->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED);
        if (isMinimized || isOccluded) {
            if (isMinimized && !didMinimizeTrim) {
                app.on_window_minimized(true);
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
