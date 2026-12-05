// Testes da lógica pura da interface (ui/ui_logic.hpp): seleção ao remover jogo, fila da
// varredura, limite de escala, decisão de renderizar no modo econômico e mensagens de erro.
// Incluído pelo tests/test_main.cpp; usa os macros e contadores de lá.

#include "ui/ui_logic.hpp"

void test_melhorias_ui(const fs::path& tempRoot) {
    (void)tempRoot;
    std::cout << "\n-- Teste: melhorias da interface (seleção, fila de varredura, escala, modo econômico, erros) --\n";
    namespace ul = sf::ui_logic;

    // --- Seleção ao remover/ocultar jogo ---
    // Lista [A B C D], selecionado C (2). Remove A (0) -> lista [B C D], C agora é o índice 1.
    SF_CHECK(ul::selection_after_removal(2, 0, 3) == 1, "Remover jogo antes do selecionado mantém o mesmo jogo (índice desce 1)");
    SF_CHECK(ul::selection_kept_same_game(2, 0), "Remover jogo antes do selecionado não troca o jogo");
    // Remove D (3), depois do selecionado: nada muda
    SF_CHECK(ul::selection_after_removal(2, 3, 3) == 2, "Remover jogo depois do selecionado não muda a seleção");
    // Remove o próprio C: fica D (que ocupou a posição 2)
    SF_CHECK(ul::selection_after_removal(2, 2, 3) == 2, "Remover o selecionado escolhe o jogo que ocupou a posição");
    SF_CHECK(!ul::selection_kept_same_game(2, 2), "Remover o selecionado troca o jogo (precisa recarregar perfil)");
    // Remove o último que estava selecionado: fica o novo último
    SF_CHECK(ul::selection_after_removal(3, 3, 3) == 2, "Remover o último selecionado escolhe o novo último");
    // Lista fica vazia
    SF_CHECK(ul::selection_after_removal(0, 0, 0) == -1, "Lista vazia fica sem seleção");
    // Sem seleção continua sem seleção
    SF_CHECK(ul::selection_after_removal(-1, 0, 4) == -1, "Sem seleção continua sem seleção");

    // --- Fila da varredura ---
    ul::ScanQueue q;
    SF_CHECK(q.request(), "Primeira varredura começa na hora");
    SF_CHECK(q.running() && !q.pending(), "Fila marca varredura em andamento");
    SF_CHECK(!q.request(), "Pedido durante varredura é enfileirado, não descartado");
    SF_CHECK(!q.request(), "Vários pedidos durante a varredura viram um só pendente");
    SF_CHECK(q.pending(), "Fila guarda o pedido pendente");
    SF_CHECK(q.finish(), "Ao terminar, a fila manda rodar de novo por causa do pendente");
    SF_CHECK(q.running() && !q.pending(), "A nova varredura fica em andamento e o pendente é consumido");
    SF_CHECK(!q.finish(), "Sem pendentes, a fila para");
    SF_CHECK(!q.running(), "Fila parada depois da última varredura");
    SF_CHECK(q.request(), "Depois de parar, novo pedido começa na hora");
}

