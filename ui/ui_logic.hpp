#pragma once

// Lógica pura da interface, sem ImGui, sem janela e sem Direct3D.
// Fica separada para poder ser testada pelo splitforge_tests (tests/test_melhorias_ui.inc)
// sem precisar linkar o ImGui nem abrir janela.

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <utility>

namespace sf::ui_logic {

// ---------------------------------------------------------------------------------------------
// Escala da interface
// ---------------------------------------------------------------------------------------------

// Limite único da escala da interface. Vale para as fontes, para o ScaleAllSizes do estilo (main.cpp)
// e para o uiScale_ usado nas medidas do SplitForgeApp, para os três nunca ficarem diferentes.
constexpr float kMinUiScale = 0.85f;
constexpr float kMaxUiScale = 2.2f;

inline float clamp_ui_scale(float scale) {
    if (!(scale == scale)) return 1.0f;  // NaN
    return std::clamp(scale, kMinUiScale, kMaxUiScale);
}

// Calcula a escala final a partir do DPI do monitor (1.0 = 96 DPI), da preferência salva
// (0 = automático, ou 90..175 %) e da largura da área de trabalho do monitor.
inline float compute_ui_scale(float dpiScale, int savedUiScalePct, int workAreaWidth) {
    const float dpi = std::max(1.0f, (dpiScale == dpiScale) ? dpiScale : 1.0f);
    float scale = dpi;
    if (savedUiScalePct >= 90 && savedUiScalePct <= 175) {
        scale = dpi * (static_cast<float>(savedUiScalePct) / 100.0f);
    } else {
        // Automático: telas 1440p/4K com o DPI do Windows em 100% continuam com texto grande e legível
        if (workAreaWidth >= 3400)      scale = std::max(dpi, 1.45f);
        else if (workAreaWidth >= 2300) scale = std::max(dpi, 1.24f);
        else if (workAreaWidth >= 1850) scale = std::max(dpi, 1.08f);
    }
    return clamp_ui_scale(scale);
}

// ---------------------------------------------------------------------------------------------
// Seleção da biblioteca ao remover/ocultar um jogo
// ---------------------------------------------------------------------------------------------

// Devolve o novo índice selecionado depois de apagar o item `removedIdx` de uma lista que agora
// tem `newCount` itens. -1 = nada selecionado.
//  - removido antes do selecionado: o selecionado desce uma posição (continua o MESMO jogo);
//  - removido o próprio selecionado: fica o jogo que ocupou a posição (ou o último da lista);
//  - removido depois do selecionado: nada muda.
inline int selection_after_removal(int selectedIdx, int removedIdx, int newCount) {
    if (newCount <= 0) return -1;
    if (selectedIdx < 0) return -1;
    int out = selectedIdx;
    if (removedIdx >= 0 && removedIdx < selectedIdx) {
        out = selectedIdx - 1;
    }
    return std::clamp(out, 0, newCount - 1);
}

// Diz se a seleção continua apontando para o mesmo jogo (true) ou se mudou de jogo (false),
// para saber se é preciso recarregar o perfil e o preflight.
inline bool selection_kept_same_game(int selectedIdx, int removedIdx) {
    return selectedIdx >= 0 && removedIdx != selectedIdx;
}

// ---------------------------------------------------------------------------------------------
// Fila da varredura (inicialização / nova varredura da biblioteca)
// ---------------------------------------------------------------------------------------------

// Usada só na thread da interface. Garante que pedidos de nova varredura feitos enquanto outra
// está rodando não se percam: ficam pendentes e rodam de novo assim que a atual termina.
class ScanQueue {
public:
    // Retorna true se a varredura deve começar agora; false se foi enfileirada.
    bool request() {
        if (running_) {
            pending_ = true;
            return false;
        }
        running_ = true;
        return true;
    }

    // Chamada quando o resultado da varredura atual foi aplicado.
    // Retorna true se havia pedido pendente: nesse caso a fila continua "rodando" e quem chamou
    // deve iniciar a próxima varredura imediatamente.
    bool finish() {
        if (pending_) {
            pending_ = false;
            return true;
        }
        running_ = false;
        return false;
    }

    bool running() const { return running_; }
    bool pending() const { return pending_; }

private:
    bool running_ = false;
    bool pending_ = false;
};

// ---------------------------------------------------------------------------------------------
// Fechamento em duas etapas: o app só sai do laço (e chama shutdown, que junta as threads) quando nada mais está rodando
// ---------------------------------------------------------------------------------------------

struct CloseState {
    int  netTasksPending   = 0;
    bool busyOverlay       = false;  // sessão iniciando/encerrando
    bool sessionRunning    = false;
    bool startupScan       = false;  // varredura da biblioteca
    bool retrobatSync      = false;
    bool preflight         = false;
    bool artFetch          = false;
};

// Tudo que o shutdown() junta precisa ter terminado; senão o laço sai com a janela visível e ela congela no join.
// (Se passar do tempo limite, o main esconde a janela antes de esperar.)
inline bool close_ready(const CloseState& s) {
    return s.netTasksPending == 0 && !s.busyOverlay && !s.sessionRunning && !s.startupScan && !s.retrobatSync &&
           !s.preflight && !s.artFetch;
}

// ---------------------------------------------------------------------------------------------
// Toast: precisa de quadros em taxa cheia?
// ---------------------------------------------------------------------------------------------

// Só a entrada (~0,22 s) e a saída (~0,25 s) animam. A saída começa a contar 550 ms antes do fim porque o modo
// econômico acorda a cada 220 ms: assim o fade nunca é perdido. No meio, o aviso parado não precisa de quadros.
inline bool toast_needs_full_rate(uint64_t now, uint64_t shownTick, uint64_t untilTick) {
    if (now >= untilTick) return false;
    if (now < shownTick + 300) return true;
    return untilTick - now < 550;
}

// Botões do controle que acabaram de ser apertados na tela rápida do RetroBat (borda de subida).
// appFocused: a janela do SplitForge está em primeiro plano.
// Sem foco não dispara nada (antes B fechava o app e A abria sessão com outro programa na frente); o estado é
// guardado mesmo assim, para um botão segurado na volta do foco não contar como aperto.
inline uint16_t quick_pad_edges(bool appFocused, uint16_t cur, uint16_t& prev) {
    const uint16_t edge = appFocused ? static_cast<uint16_t>(cur & ~prev) : uint16_t{0};
    prev = cur;
    return edge;
}

// O que é desenhado por cima da tela no fim do quadro (aviso, progresso, "Fechando...")
struct FrameOverlays {
    bool toast   = false;
    bool busy    = false;
    bool closing = false;
};
inline FrameOverlays overlays_for_frame(bool quickMode, bool busyActive, bool closingPending) {
    FrameOverlays o;
    o.busy    = busyActive;
    // Valem também na tela rápida do RetroBat: antes ela saía do quadro sem desenhar aviso nem o "Fechando..."
    (void)quickMode;
    o.toast   = true;
    o.closing = closingPending && !busyActive;
    return o;
}

// Tela rápida do RetroBat: precisa de quadros na taxa cheia para ler o controle a cada quadro?
// Só em foco e sem sessão: em segundo plano ela ignora o controle, e com a sessão rodando não lê nada (antes desenhava
// na taxa cheia o tempo todo, disputando GPU com os jogos)
inline bool quick_mode_needs_full_rate(bool quickMode, bool appFocused, bool sessionRunning) {
    return quickMode && appFocused && !sessionRunning;
}

// ---------------------------------------------------------------------------------------------
// Modo econômico: renderizar ou não quando o MsgWaitForMultipleObjects estoura o tempo
// ---------------------------------------------------------------------------------------------

inline uint64_t mix_signature(uint64_t h, uint64_t v) {
    // Mistura simples (estilo FNV/boost::hash_combine) só para detectar mudança de estado
    h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    return h;
}

// liveActivity = sessão rodando, rede ativa ou tarefa em andamento: nesses casos sempre renderiza
// para os números (ping, pacotes, progresso) continuarem atualizando.
inline bool should_render_on_idle_timeout(bool liveActivity, uint64_t lastRenderedSignature, uint64_t currentSignature) {
    return liveActivity || lastRenderedSignature != currentSignature;
}

// ---------------------------------------------------------------------------------------------
// Mensagens de erro amigáveis
// ---------------------------------------------------------------------------------------------

inline std::string lower_ascii_copy(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Converte mensagens técnicas (às vezes em inglês, vindas do núcleo) em texto simples em português.
// Mensagens que já estão em português passam sem mudança. Mensagens desconhecidas em inglês
// viram uma frase genérica com o detalhe técnico entre parênteses.
inline std::string friendly_error_text(const std::string& raw) {
    std::string msg = raw;
    while (!msg.empty() && (msg.back() == '.' || msg.back() == ' ' || msg.back() == '\n' || msg.back() == '\r')) msg.pop_back();
    if (msg.empty()) return "Erro desconhecido.";

    const std::string low = lower_ascii_copy(msg);
    struct Rule { const char* needle; const char* text; };
    static const Rule kRules[] = {
        {"wsastartup",                "A rede do Windows não respondeu. Reinicie o SplitForge e tente de novo."},
        {"session key",               "O código de convite está incompleto ou foi copiado errado. Peça um convite novo."},
        {"deriving",                  "Não foi possível preparar a criptografia da conexão. Tente de novo."},
        {"bind",                      "A porta de rede já está em uso por outro programa. Feche-o ou reinicie o PC."},
        {"opening guest",             "Não foi possível abrir a conexão de rede neste PC. Verifique o firewall."},
        {"no reachable host",         "O convite não tem um endereço alcançável. Peça ao anfitrião um convite novo."},
        {"timed out",                 "O outro PC não respondeu a tempo. Verifique a internet dos dois lados."},
        {"timeout",                   "O outro PC não respondeu a tempo. Verifique a internet dos dois lados."},
        {"access is denied",          "O Windows negou acesso. Tente abrir o SplitForge de novo."},
        {"access denied",             "O Windows negou acesso. Tente abrir o SplitForge de novo."},
    };
    for (const auto& r : kRules) {
        if (low.find(r.needle) != std::string::npos) return r.text;
    }

    // Heurística: sem nenhum caractere acentuado (UTF-8 multibyte) e com palavras comuns do inglês = mensagem em inglês
    bool hasNonAscii = false;
    for (unsigned char c : msg) {
        if (c >= 0x80) { hasNonAscii = true; break; }
    }
    static const char* kEnglishWords[] = {"failed", "error", "unable", "cannot", "could not", "unknown", "invalid", "not found", " the "};
    bool looksEnglish = false;
    if (!hasNonAscii) {
        const std::string padded = " " + low + " ";
        for (const char* w : kEnglishWords) {
            if (padded.find(w) != std::string::npos) { looksEnglish = true; break; }
        }
    }
    if (looksEnglish) return "Algo deu errado (detalhe técnico: " + msg + ").";
    return msg + ".";
}

// Copia para um buffer de texto do ImGui; se precisar cortar, recua até o início de um caractere UTF-8:
// cortar no meio de um caractere de 3 bytes (japonês, chinês) gerava texto inválido que depois era
// gravado de volta no perfil.
inline void copy_utf8_to_buf(char* dst, size_t dstSize, const std::string& src) {
    if (!dst || dstSize == 0) return;
    size_t n = std::min(src.size(), dstSize - 1);
    if (n < src.size()) {
        while (n > 0 && (static_cast<unsigned char>(src[n]) & 0xC0u) == 0x80u) --n;
    }
    for (size_t i = 0; i < n; ++i) dst[i] = src[i];
    dst[n] = '\0';
}

}  // namespace sf::ui_logic
