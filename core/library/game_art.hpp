#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <vector>

namespace sf {

struct GameArtPaths {
    std::filesystem::path heroPath;     // library_hero.jpg widescreen ou library_header.jpg / header.jpg
    std::filesystem::path logoPath;     // logo.png transparente do jogo, se houver
    std::filesystem::path headerPath;   // Miniatura horizontal library_header.jpg / header.jpg
    std::filesystem::path capsulePath;  // Capa vertical library_600x900.jpg / library_capsule.jpg, se houver
    std::filesystem::path iconPath;     // .ico oficial da Steam ou ícone 32x32 do librarycache, se houver
};

// Pasta padrão do cache local de artes (%LOCALAPPDATA%\SplitForge\art_cache)
std::filesystem::path default_art_cache_dir();

// Descobre as raízes válidas de librarycache da Steam + o cache local de artes do SplitForge
std::vector<std::filesystem::path> discover_steam_cache_dirs();

// Procura em HKLM Uninstall\Steam App <appId>\DisplayIcon um arquivo .ico oficial em alta resolução
std::filesystem::path find_steam_uninstall_icon(uint32_t steamAppId);

// Resolve os caminhos de hero, logo, header e ícone entre arquivos diretos, subpastas com hash de 2025/2026 e arquivos planos antigos.
// Nunca carrega arte para AppID 0 ou 480 (placeholder Spacewar) e nunca usa library_hero_blur.jpg como hero.
GameArtPaths find_steam_art(uint32_t steamAppId,
                            const std::vector<std::filesystem::path>& cacheDirs,
                            bool checkRegistryIcon = true);

// Para *-Win64-Shipping.exe da Unreal enterrado em Binaries\Win64\, prefere o .exe inicializador da raiz
// para extrair o ícone (ele tem o ícone real do jogo em vez do U genérico da Unreal).
std::filesystem::path find_preferred_icon_exe(const std::filesystem::path& installDir,
                                              const std::filesystem::path& exePath);

// Baixa uma única vez hero/logo/header que faltam do CDN público da Steam para artCacheRoot/<appId>/
// em jogos com um AppID real da Steam no disco (ex.: downloads externos com OnlineFix.ini / steam_appid.txt).
// Não lança exceção, valida os bytes mágicos de JPEG/PNG e grava um carimbo .checked para que offline/404 nunca trave.
bool fetch_missing_steam_cdn_art(uint32_t steamAppId,
                                 const std::filesystem::path& artCacheRoot,
                                 GameArtPaths& inOutArt,
                                 const std::atomic<bool>* cancelFlag = nullptr);

// Só para testes: troca o servidor das capas (vazio = CDN da Steam por HTTPS)
void set_art_cdn_host_for_tests(const std::wstring& host, uint16_t port, bool https);

}  // namespace sf
