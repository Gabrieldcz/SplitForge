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

}  // namespace sf::ui_logic
