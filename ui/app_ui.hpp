#pragma once

#include "core/input/device_manager.hpp"
#include "core/launcher/preflight.hpp"
#include "core/launcher/session_manager.hpp"
#include "core/library/game_library.hpp"
#include "core/network/direct_tunnel.hpp"
#include "core/network/lan_network.hpp"
#include "core/profile/game_profile.hpp"
#include "core/retrobat/retrobat_sync.hpp"
#include "core/window/window_manager.hpp"
#include "shared/layout_math.hpp"
#include "ui/texture_manager.hpp"
#include "core/diagnostics/logger.hpp"
#include "ui/ui_logic.hpp"

#include <d3d11.h>
#include <imgui.h>
#include <windows.h>

#include <array>
#include <atomic>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace sf {

struct UiFonts {
    ImFont* regular = nullptr;
    ImFont* bold    = nullptr;
    ImFont* heading = nullptr;
    ImFont* title   = nullptr;
    ImFont* small   = nullptr;
};

enum class MainNavView {
    Library  = 0,
    Network  = 1,
    Settings = 2,
    Logs     = 3,
};

enum class GameSubTab {
    Session = 0,
    Profile = 1,
};

struct RetroBatLaunchRequest {
    bool              active       = false;
    RetroBatGameEntry entry{};
    std::string       mode         = "quick";  // "quick", "2p_auto".."6p_auto", "gui"
};

class SplitForgeApp {
public:
    ~SplitForgeApp();

    // Inicialização rápida sem bloqueio (~10 ms): define caminhos, carrega a textura do logo da marca e dispara o worker de inicialização em segundo plano
    bool init(HWND hostHwnd,
              ID3D11Device* d3dDevice,
              const UiFonts& fonts,
              float uiScale = 1.0f,
              const RetroBatLaunchRequest& retrobatReq = {});
    // Perda do dispositivo gráfico (TDR/driver reiniciado): on_device_lost() antes de destruir o device antigo,
    // on_device_reset() depois de criar o novo (main.cpp também reinicia o backend DX11 do ImGui).
    void on_device_lost();
    void on_device_reset(ID3D11Device* newDevice);
    void shutdown();

    // Escala da interface: main.cpp reconstrói fontes/estilo (DPI novo ou preferência trocada) e avisa o app
    void on_ui_scale_changed(const UiFonts& fonts, float uiScale);
    bool consume_ui_scale_change(int* outUiScalePercent);

    void on_hotkey(int hotkeyId);
    void on_raw_input(LPARAM lParam);
    void on_user_activity();
    void on_window_minimized(bool minimized);
    void end_frame() { textures_.end_frame(); }  // Depois do Present: libera texturas que saíram do cache no quadro
    void poll_background_tasks();
    void tick_background_session();
    bool needs_active_rendering() const;
    // Modo econômico: quando o MsgWaitForMultipleObjects estoura o tempo sem eventos, main.cpp só desenha
    // se has_live_activity() ou se idle_signature() mudou desde o último quadro desenhado.
    bool     has_live_activity() const;
    uint64_t idle_signature();
    bool is_low_power_mode() const { return settings_.lowPowerMode; }
    bool is_session_running() const { return sessionMgr_.is_running(); }
    bool wants_exit() const { return wantsExit_.load(); }

    // Fechamento em duas etapas: begin_close() encerra a sessão e as conexões de rede em segundo plano (a janela
    // continua desenhando "Aguardando os jogos salvarem…" / "Fechando conexões…"); quando close_ready() fica true
    // (ou estoura close_wait_ms()), main chama shutdown().
    void begin_close();
    bool close_ready() const {
        ui_logic::CloseState s;
        s.netTasksPending = netTasksPending_.load();
        s.busyOverlay     = busyOverlayActive_.load();
        s.sessionRunning  = sessionMgr_.is_running();
        s.startupScan     = startupInProgress_.load();
        s.retrobatSync    = retrobatBusy_.load();
        s.preflight       = preflightRunning_;
        s.artFetch        = artFetchRunning_.load();
        return ui_logic::close_ready(s);
    }
    // Tempo máximo de espera do fechamento: maior quando há jogos abertos (o núcleo espera até close_grace_ms)
    uint64_t close_wait_ms() const { return closeWaitMs_; }
    void render_frame();

    // Modo de captura de telas (desenvolvimento, SPLITFORGE_CAPTURE_DIR): pronto depois da varredura inicial;
    // capture_select troca para a tela de índice "step" e devolve o nome dela (nullptr quando acabaram).
    bool        capture_ready() const { return startupComplete_.load(); }

    // Barra de título própria: o ponto (em pixels do cliente) é área de arrastar a janela? Usado no WM_NCHITTEST.
    bool is_caption_at(int x, int y) const;
    const char* capture_select(int step);

private:
    struct StartupPayload {
        AppSettings                    settings;
        std::vector<GameProfile>       profiles;
        std::vector<GameEntry>         games;
        std::vector<MonitorInfo>       monitors;
        std::vector<AudioOutputDevice> audioDevices;
        std::vector<HidGamepadInfo>    hidGamepads;
        std::array<XInputSlotState, 4> xinputSlots{};
        std::vector<NetworkAdapterInfo> networkAdapters;
        std::vector<std::filesystem::path> steamCacheDirs;
        std::unordered_map<std::string, GameArtPaths> artByGameId;
        std::unordered_map<std::string, std::filesystem::path> sidebarIconExeByGameId;
        std::vector<std::filesystem::path> retrobatRoots;
        int                            recoveredBackups = 0;
        bool                           settingsFromDisk = false;  // true só na primeira carga
    };

    void begin_async_startup(bool isRescan = false);
    void start_startup_worker(bool isRescan);
    void begin_async_art_fetch();
    void poll_async_tasks();
    void begin_async_preflight();
    void begin_async_launch();
    void begin_async_stop();

    LoadedTexture get_game_sidebar_icon(const GameEntry& game);
    void load_brand_logo();
    void auto_pair_player_controllers();
    void select_game(int index);
    // Tira o jogo da lista (ocultar ou remover) e ajusta a seleção para continuar no jogo certo
    void remove_game_at(int index);
    int  max_allowed_players() const;
    int  count_players_on_monitor(int monIdx) const;
    void ensure_monitor_state_valid();
    void apply_monitor_distribution(const std::vector<int>& countsPerMonitor);
    void distribute_players_evenly();
    void recompute_slot_rects();

    // Telas de renderização
    void draw_title_bar(bool showNav);
    void draw_toast();
    void draw_splash_loading_screen();
    void draw_retrobat_quick_launch();
    void handle_retrobat_gamepad_nav();
    void draw_busy_modal_overlay();
    void draw_closing_overlay();
    void draw_sidebar();
    void draw_game_detail_view();
    void draw_hero_banner(const GameEntry& game);
    void draw_action_strip(const GameEntry& game);
    void draw_session_workspace();
    void draw_player_panel(int index);
    void draw_monitor_preview();
    void draw_preset_picker();
    void draw_preflight_and_telemetry();
    // Bloqueios/avisos do preflight e o último erro ao iniciar, mostrados logo abaixo do botão de jogar
    void draw_launch_issues();
    void draw_profile_subtab(const GameEntry& game);
    void draw_network_view();
    void draw_settings_view();
    void draw_logs_view();

    // Notificação no canto inferior direito. show_toast só na thread da UI; threads de trabalho usam post_toast_from_worker.
    void show_toast(std::string message, bool isError, uint32_t durationMs);
    void post_toast_from_worker(std::string message, bool isError, uint32_t durationMs);

    std::filesystem::path browse_exe_dialog();
    std::filesystem::path browse_folder_dialog(const wchar_t* title);

    float s(float px) const { return px * uiScale_; }

    // Barra de título desenhada pelo app: altura e retângulos clicáveis do último quadro (o resto arrasta a janela)
    struct HotRect { float x0, y0, x1, y1; };
    float                titleBarH_ = 0.0f;
    std::vector<HotRect> titleHotRects_;

    HWND           hostHwnd_  = nullptr;
    ID3D11Device*  d3dDevice_ = nullptr;
    UiFonts        fonts_{};
    float          uiScale_   = 1.0f;
    bool           uiScaleChangeRequested_ = false;  // Preferência de tamanho trocada nas Configurações
    TextureManager textures_;
    LoadedTexture  brandLogoTex_{};

    std::filesystem::path exeDir_;
    std::filesystem::path appDataDir_;
    std::filesystem::path settingsPath_;
    std::filesystem::path hookDllPath_;

    AppSettings                                   settings_;
    GameLibrary                                   library_;
    DeviceManager                                 deviceMgr_;
    SessionManager                                sessionMgr_;
    DirectTunnel                                  directTunnel_;
    // Tarefas de rede (iniciar/encerrar túnel) rodam em directNetThread_, nunca na thread da UI.
    // run_net_task encadeia: a thread nova espera a anterior terminar antes de rodar a sua tarefa.
    void run_net_task(std::function<void()> task);
    void begin_async_net_stop();
    std::thread                                   directNetThread_;
    std::atomic<int>                              netTasksPending_{0};
    std::atomic<bool>                             directNetStopping_{false};
    std::atomic<bool>                             directNetBusy_{false};
    std::string                                   directNetLastErr_;
    char                                          directInviteInBuf_[320]{};
    char                                          directPunchInBuf_[256]{};
    int                                           directGamePort_ = 0;
    // Firewall do Windows no anfitrião (lido quando a sala abre; o botão pede o UAC para liberar)
    void check_direct_firewall_async();
    std::atomic<bool>                             directFwChecked_{false};
    std::atomic<bool>                             directFwNeedsFix_{false};
    std::atomic<bool>                             directFwFixing_{false};
    std::string                                   directFwProfile_;   // protegido por asyncMu_
    std::string                                   directFwBlockText_; // protegido por asyncMu_

    std::vector<GameEntry>                        games_;
    std::vector<GameProfile>                      profiles_;
    std::vector<MonitorInfo>                      monitors_;
    std::vector<AudioOutputDevice>                audioDevices_;
    std::vector<HidGamepadInfo>                   hidGamepads_;
    uint64_t                                      hidListSignature_ = 0;     // assinatura da lista de dispositivos do Windows
    bool                                          hidListDirty_     = false; // entrada de um controle que não está na lista
    uint64_t                                      idleHidSignature_ = 0;     // mesma assinatura, lida no modo ocioso
    std::array<XInputSlotState, 4>                xinputSlots_{};
    std::vector<NetworkAdapterInfo>               networkAdapters_;
    std::vector<std::filesystem::path>            steamCacheDirs_;
    std::unordered_map<std::string, GameArtPaths> artByGameId_;
    std::unordered_map<std::string, std::filesystem::path> sidebarIconExeByGameId_;

    int             selectedGameIdx_   = -1;
    GameProfile     activeProfile_;
    PreflightReport preflight_;

    // Navegação
    MainNavView     navView_           = MainNavView::Library;
    GameSubTab      gameSubTab_        = GameSubTab::Session;

    // Opções de tela dividida (até 6 jogadores por monitor, até kMaxTotalPlayers com vários monitores)
    int                             playerCount_       = 2;
    LayoutPreset                    layoutPreset_      = LayoutPreset::TwoHorizontal;
    AspectFitMode                   aspectFitMode_     = AspectFitMode::Fit16x9;
    int                             primaryMonitorIdx_ = 0;
    bool                            coverTaskbar_      = true;
    bool                            minimizeOnLaunch_  = true;
    int                             gapPx_             = 0;
    std::vector<MonitorSplitLayout> perMonitorLayouts_;
    std::vector<PlayerSlotConfig>   playerSlots_;

    // Estado assíncrono (elimina TODOS os travamentos de UI e telas brancas/com cursor girando!)
    std::atomic<bool>  startupComplete_{false};
    std::atomic<bool>  startupInProgress_{false};
    std::atomic<bool>  startupReadyToApply_{false};
    ui_logic::ScanQueue scanQueue_;  // Só na thread da UI: enfileira novas varreduras pedidas durante outra
    std::atomic<bool>  stopRequested_{false};
    std::atomic<bool>  wantsExit_{false};
    bool               closing_ = false;  // begin_close() já foi chamado
    uint64_t           closeWaitMs_ = 4000;
    std::thread        startupThread_;
    StartupPayload     pendingStartup_;
    std::thread        artFetchThread_;
    std::atomic<bool>  artFetchReady_{false};
    std::atomic<bool>  artFetchRunning_{false};  // A thread de capas ainda está baixando
    bool               artFetchAgain_ = false;    // Só na thread da UI: refazer a busca quando a atual terminar
    std::unordered_map<std::string, GameArtPaths> pendingArtUpdates_;
    mutable std::mutex asyncMu_;
    std::string        startupStageText_ = "Inicializando SplitForge...";
    float              startupProgress_  = 0.08f;

    // Preflight assíncrono: uma thread por vez (preflightThread_), juntada no shutdown; o pedido mais recente
    // feito enquanto ela roda fica em queuedPreflight_ e começa quando ela terminar.
    struct PreflightRequest {
        uint64_t              gen = 0;
        GameEntry             game;
        GameProfile           profile;
        AppSettings           settings;
        std::filesystem::path hookDll;
        int                   playerCount = 0;
    };
    void start_preflight_worker(PreflightRequest req);

    std::atomic<uint64_t> preflightGen_{0};
    std::atomic<bool>     preflightReady_{false};
    uint64_t              preflightReadyGen_ = 0;
    PreflightReport       pendingPreflight_;
    std::thread           preflightThread_;
    bool                  preflightRunning_   = false;  // Só na thread da UI
    bool                  hasQueuedPreflight_ = false;  // Só na thread da UI
    // Geração do preflight cujo resultado está em preflight_; diferente de preflightGen_ = ainda calculando
    // para o jogo/ajuste atual. "Jogar" nesse meio tempo espera o resultado (launchAfterPreflight_).
    uint64_t              preflightAppliedGen_  = 0;    // Só na thread da UI
    bool                  launchAfterPreflight_ = false;  // Só na thread da UI
    PreflightRequest      queuedPreflight_;

    // Iniciar / Parar assíncrono
    std::atomic<bool>  busyOverlayActive_{false};
    std::atomic<bool>  busyTaskFinished_{false};
    bool               busyTaskIsLaunch_  = true;
    bool               busyTaskSucceeded_ = false;
    std::string        busyTitle_;
    std::string        busyStepText_;
    std::string        busyResultErr_;
    float              busyProgress_      = 0.0f;
    std::thread        sessionWorker_;

    // Estado transitório da UI
    char        searchBuf_[128]{};
    char        coldClientPathBuf_[1024]{};  // Caminhos em UTF-8: 3 bytes por caractere em japonês/chinês
    char        goldbergPathBuf_[1024]{};
    char        instanceRootBuf_[1024]{};
    char        launchArgsBuf_[2048]{};
    char        steamApiRelBuf_[1024]{};
    char        newPeerIpBuf_[64]{};
    char        inviteCodeBuf_[128]{};
    int         inviteOffsetChoice_ = 4;
    std::string lastLaunchError_;  // Motivo completo da última falha ao iniciar (mostrado inteiro, sem cortar)
    std::string toastMessage_;
    bool        toastIsError_      = false;
    uint64_t    toastUntilTick_    = 0;
    uint64_t    toastShownTick_    = 0;
    // Toast vindo de thread de trabalho (protegido por asyncMu_), aplicado no poll_async_tasks
    bool        pendingToastReady_ = false;
    std::string pendingToastMessage_;
    bool        pendingToastIsError_ = false;
    uint32_t    pendingToastMs_    = 0;
    int         bindingPlayerIdx_  = -1;
    std::wstring lastActiveHidPath_;
    uint64_t    lastActiveHidTick_ = 0;
    uint64_t    lastPollTick_      = 0;
    uint64_t    lastSessionTick_   = 0;
    uint64_t    lastActivityTick_  = 0;
    uint64_t    uiDirtySeq_        = 0;  // Sobe a cada resultado aplicado na UI (varredura, arte, preflight, toast...)
    uint64_t    lastIdlePadCheckTick_ = 0;
    uint64_t    idlePadMask_       = 0;  // Controles XInput conectados na última checagem do modo econômico
    bool        windowMinimized_   = false;
    bool        logAutoScroll_     = true;
    int         logMinLevel_       = 0;  // Nível mínimo exibido na tela de logs (0=Depuração .. 3=Erro)
    // Cópia dos logs da tela: só é refeita quando chega log novo ou o nível muda (antes, 2000 entradas por quadro)
    uint64_t              logRevision_      = 0;
    int                   logShownLevel_    = -1;
    std::vector<LogEntry> logCache_;
    std::vector<LogEntry> logFiltered_;

    // Integração com o RetroBat e estado do Início Rápido guiado por controle
    RetroBatLaunchRequest              retrobatReq_{};
    bool                               retrobatQuickMode_            = false;
    bool                               retrobatAutoLaunchPending_    = false;
    bool                               retrobatAutoExitAfterSession_ = false;
    bool                               sessionWasRunning_            = false;
    int                                quickFocusRow_                = 3;  // 0=Jogadores, 1=Layout, 2=Proporção, 3=Iniciar, 4=GUI completa/Voltar
    std::array<uint16_t, 4>            prevQuickPadButtons_{};
    uint64_t                           lastQuickNavTick_             = 0;
    std::vector<std::filesystem::path> detectedRetroBatRoots_;
    // Exes manuais removidos nesta execução: uma varredura que já estava rodando ainda os traria de volta
    std::vector<std::string>           removedManualExesLower_;  // Só na thread da UI
    std::vector<std::filesystem::path> manualRetroBatRoots_;  // Escolhidas em "Escolher pasta"; sobrevivem às novas varreduras
    std::thread                        retrobatWorker_;
    std::atomic<bool>                  retrobatBusy_{false};
};

}  // namespace sf
