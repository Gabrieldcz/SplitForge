#pragma once

// Componentes visuais do SplitForge desenhados sobre o ImGui: interruptor, botões com ícone, cartões,
// chips, controle segmentado e sombra suave. Usam as cores de ui_theme.hpp.

#include "ui/ui_theme.hpp"

#include <imgui.h>

#include <string>

namespace sf::ui {

enum class ButtonKind { Primary, Secondary, Ghost, Danger };

// Escala da interface (DPI x preferência), definida pelo app sempre que muda
void  SetScale(float scale);
float S(float px);

// Interruptor no estilo do Windows 11 no lugar da caixa de seleção. Mesmo contrato do ImGui::Checkbox:
// devolve true no clique (o valor já foi trocado) e o rótulo aceita "##id".
bool Toggle(const char* label, bool* v);

// Botão com ícone opcional (glifo de theme::icon) à esquerda do texto
bool Button(const char* label, ButtonKind kind, ImVec2 size = ImVec2(0, 0), const char* icon = nullptr);

// Botão quadrado só com ícone (dica opcional ao passar o mouse)
bool IconButton(const char* id, const char* icon, ImVec2 size, const char* tooltip = nullptr, bool active = false);

// Cartão: fundo de superfície, borda fina e cantos arredondados. Altura automática pelo conteúdo.
void BeginCard(const char* id, float width = 0.0f, ImVec2 padding = ImVec2(-1, -1));
void EndCard();

// Título de seção (semibold) com descrição opcional em cinza logo abaixo
void SectionTitle(ImFont* font, const char* title, const char* subtitle = nullptr);

// Rótulo pequeno em maiúsculas para separar grupos ("BIBLIOTECA")
void Overline(ImFont* font, const char* text);

// Etiqueta arredondada (fundo translúcido da cor dada) desenhada na posição atual, sem interação
void Chip(const char* text, ImU32 color, ImFont* font = nullptr);

// Ponto colorido + texto, alinhado com a altura de um campo
void StatusDot(const char* text, ImU32 color);

// Controle segmentado: um botão por opção, o selecionado em destaque. Devolve o índice clicado ou -1.
int Segmented(const char* id, const char* const* labels, int count, int selected, float itemWidth, float height);

// Sombra suave em volta de um retângulo arredondado (várias camadas translúcidas)
void SoftShadow(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float rounding, float spread, ImU32 color);

// Combo com seta fina (chevron) no lugar do triângulo cheio do ImGui. Mesmo contrato de ImGui::BeginCombo/Combo;
// depois de BeginCombo devolver true, feche com ImGui::EndCombo().
bool BeginCombo(const char* label, const char* preview, ImGuiComboFlags flags = 0);
bool Combo(const char* label, int* current, const char* const items[], int count);

// Texto de dica (tooltip) com quebra de linha quando o item anterior está sob o mouse
void HoverHint(const char* text);

}  // namespace sf::ui
