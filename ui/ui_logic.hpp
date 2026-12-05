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

}  // namespace sf::ui_logic
