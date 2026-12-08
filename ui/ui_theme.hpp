#pragma once

// Design system do SplitForge: cores, ícones e medidas usados por todas as telas.
// Uma cor de destaque só (cobre, a da marca), superfícies em camadas de grafite e texto em três níveis.

#include <imgui.h>

namespace sf::theme {

// Converte #RRGGBB (+ alfa) em ImU32 / ImVec4 em tempo de compilação
constexpr ImU32 rgb(unsigned hex, unsigned a = 255) {
    return (static_cast<ImU32>(a) << 24) | (static_cast<ImU32>(hex & 0xFF) << 16) |
           (static_cast<ImU32>((hex >> 8) & 0xFF) << 8) | static_cast<ImU32>((hex >> 16) & 0xFF);
}
inline ImVec4 vec(unsigned hex, float a = 1.0f) {
    return ImVec4(((hex >> 16) & 0xFF) / 255.0f, ((hex >> 8) & 0xFF) / 255.0f, (hex & 0xFF) / 255.0f, a);
}

// Superfícies (do fundo para a frente)
inline constexpr unsigned kBg0      = 0x0B0C0F;  // fundo do conteúdo
inline constexpr unsigned kBg1      = 0x101116;  // barra de título e barra lateral
inline constexpr unsigned kSurface  = 0x15171D;  // cartões
inline constexpr unsigned kSurface2 = 0x1B1E25;  // campos, hover
inline constexpr unsigned kSurface3 = 0x23272F;  // selecionado, pressionado
inline constexpr unsigned kBorder   = 0x23262D;
inline constexpr unsigned kBorder2  = 0x30343D;

// Texto
inline constexpr unsigned kText  = 0xEDEFF3;
inline constexpr unsigned kText2 = 0xA3AAB7;
inline constexpr unsigned kText3 = 0x6B7280;

// Destaque e estados
inline constexpr unsigned kAccent      = 0xF0762C;  // cobre da marca
inline constexpr unsigned kAccentHover = 0xFF8A45;
inline constexpr unsigned kAccentPress = 0xD9661F;
inline constexpr unsigned kSuccess     = 0x34C77B;
inline constexpr unsigned kWarning     = 0xF2B23A;
inline constexpr unsigned kDanger      = 0xEF5B5B;
inline constexpr unsigned kInfo        = 0x4A9EF2;

// Ícones da Segoe Fluent Icons / Segoe MDL2 Assets (mesclados nas fontes de texto em main.cpp)
namespace icon {
inline constexpr const char* Search    = "\xEE\x9C\xA1";  // E721
inline constexpr const char* Add       = "\xEE\x9C\x90";  // E710
inline constexpr const char* Folder    = "\xEE\xA2\xB7";  // E8B7
inline constexpr const char* Refresh   = "\xEE\x9C\xAC";  // E72C
inline constexpr const char* Play      = "\xEE\x9D\xA8";  // E768
inline constexpr const char* Stop      = "\xEE\x9C\x9A";  // E71A
inline constexpr const char* Library   = "\xEE\xA3\xB1";  // E8F1
inline constexpr const char* Globe     = "\xEE\x9D\xB4";  // E774
inline constexpr const char* Settings  = "\xEE\x9C\x93";  // E713
inline constexpr const char* List      = "\xEE\xA3\xBD";  // E8FD
inline constexpr const char* Minimize  = "\xEE\xA4\xA1";  // E921
inline constexpr const char* Maximize  = "\xEE\xA4\xA2";  // E922
inline constexpr const char* Restore   = "\xEE\xA4\xA3";  // E923
inline constexpr const char* Close     = "\xEE\xA2\xBB";  // E8BB
inline constexpr const char* Gamepad   = "\xEE\x9F\xBC";  // E7FC
inline constexpr const char* Keyboard  = "\xEE\x9D\xA5";  // E765
inline constexpr const char* Monitor   = "\xEE\x9F\xB4";  // E7F4
inline constexpr const char* Volume    = "\xEE\x9D\xA7";  // E767
inline constexpr const char* Warning   = "\xEE\x9E\xBA";  // E7BA
inline constexpr const char* Error     = "\xEE\xA8\xB9";  // EA39
inline constexpr const char* Check     = "\xEE\x9C\xBE";  // E73E
inline constexpr const char* Info      = "\xEE\xA5\x86";  // E946
inline constexpr const char* People    = "\xEE\x9C\x96";  // E716
inline constexpr const char* Copy      = "\xEE\xA3\x88";  // E8C8
inline constexpr const char* Fit       = "\xEE\xA6\xA6";  // E9A6 (ajustar à tela)
inline constexpr const char* Lock      = "\xEE\x9C\xAE";  // E72E
inline constexpr const char* Link      = "\xEE\x9C\x9B";  // E71B
inline constexpr const char* ChevronR  = "\xEE\x9D\xAC";  // E76C
inline constexpr const char* ChevronD  = "\xEE\x9C\x8D";  // E70D
}  // namespace icon

// Codepoints acima, para montar a faixa de glifos do atlas (pares início/fim terminados em 0)
inline constexpr ImWchar kIconRanges[] = {
    0xE70D, 0xE70D, 0xE710, 0xE710, 0xE713, 0xE713, 0xE716, 0xE716, 0xE71A, 0xE71B, 0xE721, 0xE721, 0xE72C, 0xE72C,
    0xE72E, 0xE72E, 0xE73E, 0xE73E, 0xE765, 0xE765, 0xE767, 0xE768, 0xE76C, 0xE76C, 0xE774, 0xE774,
    0xE7BA, 0xE7BA, 0xE7F4, 0xE7F4, 0xE7FC, 0xE7FC, 0xE8B7, 0xE8B7, 0xE8BB, 0xE8BB,
    0xE8C8, 0xE8C8, 0xE8F1, 0xE8F1, 0xE8FD, 0xE8FD, 0xE921, 0xE923, 0xE946, 0xE946, 0xE9A6, 0xE9A6,
    0xEA39, 0xEA39, 0,
};

}  // namespace sf::theme
