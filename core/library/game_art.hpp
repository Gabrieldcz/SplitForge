#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <vector>

namespace sf {

struct GameArtPaths {
    std::filesystem::path heroPath;     // Widescreen library_hero.jpg or library_header.jpg / header.jpg
    std::filesystem::path logoPath;     // Transparent game logo.png if available
    std::filesystem::path headerPath;   // Horizontal thumbnail library_header.jpg / header.jpg
    std::filesystem::path capsulePath;  // Portrait box art library_600x900.jpg / library_capsule.jpg if available
    std::filesystem::path iconPath;     // Official Steam .ico or 32x32 librarycache icon if available
};

// Default local art cache directory (%LOCALAPPDATA%\SplitForge\art_cache)
std::filesystem::path default_art_cache_dir();

// Discovers valid Steam librarycache roots + SplitForge local art cache
std::vector<std::filesystem::path> discover_steam_cache_dirs();

// Checks HKLM Uninstall\Steam App <appId>\DisplayIcon for an official high-res .ico file
std::filesystem::path find_steam_uninstall_icon(uint32_t steamAppId);

// Resolves hero, logo, header, and icon paths across direct, 2025/2026 hashed subdirs, and legacy flat files.
// Never loads art for AppID 0 or 480 (Spacewar placeholder) and never uses library_hero_blur.jpg as hero.
GameArtPaths find_steam_art(uint32_t steamAppId,
                            const std::vector<std::filesystem::path>& cacheDirs,
                            bool checkRegistryIcon = true);

// For Unreal *-Win64-Shipping.exe buried in Binaries\Win64\, prefers the root bootstrapper .exe
// for icon extraction (which carries the real game icon instead of Unreal's generic U icon).
std::filesystem::path find_preferred_icon_exe(const std::filesystem::path& installDir,
                                              const std::filesystem::path& exePath);

// Downloads missing hero/logo/header once from Steam's public CDN into artCacheRoot/<appId>/
// for games with a real on-disk Steam AppID (e.g., external downloads with OnlineFix.ini / steam_appid.txt).
// Non-throwing, validates JPEG/PNG magic bytes, writes a .checked stamp so offline/404 never stalls.
bool fetch_missing_steam_cdn_art(uint32_t steamAppId,
                                 const std::filesystem::path& artCacheRoot,
                                 GameArtPaths& inOutArt,
                                 const std::atomic<bool>* cancelFlag = nullptr);

}  // namespace sf
