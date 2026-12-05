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

    // --- Escala da interface com limite ---
    SF_CHECK(ul::compute_ui_scale(4.0f, 0, 1920) == ul::kMaxUiScale, "DPI 400% fica limitado ao máximo da interface");
    SF_CHECK(ul::compute_ui_scale(2.0f, 150, 1920) == ul::kMaxUiScale, "DPI 200% x 150% fica limitado ao máximo");
    SF_CHECK(ul::compute_ui_scale(1.0f, 90, 1366) >= ul::kMinUiScale, "Escala 90% nunca fica abaixo do mínimo");
    SF_CHECK(ul::compute_ui_scale(1.0f, 0, 1366) == 1.0f, "1366px a 100% de DPI fica em 1.0");
    SF_CHECK(ul::compute_ui_scale(1.0f, 0, 3840) == 1.45f, "4K a 100% de DPI usa a escala automática 1.45");
    SF_CHECK(ul::compute_ui_scale(1.5f, 0, 2560) == 1.5f, "DPI maior que a escala automática prevalece");
    SF_CHECK(ul::compute_ui_scale(1.25f, 125, 1920) > 1.56f && ul::compute_ui_scale(1.25f, 125, 1920) < 1.57f,
             "Preferência 125% multiplica o DPI do monitor");
    SF_CHECK(ul::clamp_ui_scale(0.1f) == ul::kMinUiScale && ul::clamp_ui_scale(9.0f) == ul::kMaxUiScale,
             "clamp_ui_scale respeita os dois limites");

    // --- Modo econômico: renderizar no timeout só se algo mudou ---
    const uint64_t sigA = ul::mix_signature(ul::mix_signature(0, 1), 2);
    const uint64_t sigB = ul::mix_signature(ul::mix_signature(0, 1), 3);
    SF_CHECK(sigA != sigB, "Assinatura muda quando um estado visível muda");
    SF_CHECK(!ul::should_render_on_idle_timeout(false, sigA, sigA), "Parado e sem mudança: não renderiza no timeout");
    SF_CHECK(ul::should_render_on_idle_timeout(false, sigA, sigB), "Parado com mudança: renderiza no timeout");
    SF_CHECK(ul::should_render_on_idle_timeout(true, sigA, sigA), "Com sessão/rede ativa: continua renderizando");

    // --- Mensagens de erro amigáveis ---
    const std::string e1 = ul::friendly_error_text("Failed binding DirectNet UDP tunnel port 47590");
    SF_CHECK(e1.find("porta") != std::string::npos && e1.find("Failed") == std::string::npos,
             "Erro de porta em inglês vira frase em português");
    const std::string e2 = ul::friendly_error_text("Invalid DirectNet session key in invite code.");
    SF_CHECK(e2.find("convite") != std::string::npos, "Chave inválida no convite vira mensagem sobre o convite");
    const std::string e3 = ul::friendly_error_text("Something weird failed");
    SF_CHECK(e3.rfind("Algo deu errado", 0) == 0 && e3.find("Something weird failed") != std::string::npos,
             "Erro desconhecido em inglês ganha prefixo em português e mantém o detalhe");
    const std::string e4 = ul::friendly_error_text("Não foi possível abrir o jogo");
    SF_CHECK(e4 == "Não foi possível abrir o jogo.", "Mensagem já em português passa sem mudança");
    SF_CHECK(ul::friendly_error_text("") == "Erro desconhecido.", "Mensagem vazia vira 'Erro desconhecido.'");
}

