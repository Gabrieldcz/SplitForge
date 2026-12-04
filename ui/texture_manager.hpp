#pragma once

#include "core/library/game_art.hpp"

#include <d3d11.h>
#include <imgui.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sf {

struct LoadedTexture {
    ID3D11ShaderResourceView* srv    = nullptr;
    int                       width  = 0;
    int                       height = 0;

    bool valid() const { return srv != nullptr && width > 0 && height > 0; }
    ImTextureID id() const { return reinterpret_cast<ImTextureID>(srv); }
};

class TextureManager {
public:
    static constexpr size_t kMaxUnpinnedTextures = 6;
    static constexpr size_t kMaxUnpinnedVramBytes = 16ULL * 1024ULL * 1024ULL;  // 16 MB cap for weak PCs / iGPUs

    TextureManager() = default;
    ~TextureManager();

    void init(ID3D11Device* device);
    void shutdown();

    // Loads PNG/JPG/BMP/ICO via WIC with automatic downscaling (low-VRAM friendly) and LRU eviction for large art
    LoadedTexture get_or_load_image(const std::filesystem::path& filePath,
                                    int maxDimW = 1280,
                                    int maxDimH = 720,
                                    bool pinInCache = false);

    // Extracts 32x32 Win32 application icon from any .exe via SHGetFileInfoW + WIC (pinned, tiny ~4 KB each)
    LoadedTexture get_or_load_exe_icon(const std::filesystem::path& exePath);

    // Releases all unpinned hero/logo textures immediately (called on minimize or game launch to free VRAM!)
    void evict_large_textures();

    size_t unpinned_vram_bytes() const;
    size_t total_vram_bytes() const;
    size_t cached_texture_count() const { return cache_.size(); }

    // Pure aspect-preserving downscale math (never upscales)
    static std::pair<int, int> compute_scaled_dimensions(int srcW, int srcH, int maxW, int maxH);

    // Locates Steam librarycache folders + SplitForge local art cache cleanly
    static std::vector<std::filesystem::path> discover_steam_cache_dirs();

    // Finds official Steam hero banner, transparent logo, header, and icon art for an AppID
    static GameArtPaths find_steam_art(uint32_t steamAppId, const std::vector<std::filesystem::path>& cacheDirs);

private:
    struct CacheEntry {
        LoadedTexture tex{};
        bool          pinned      = false;
        uint64_t      lastUsedSeq = 0;
        size_t        vramBytes   = 0;
    };

    LoadedTexture create_d3d_texture_rgba(const uint8_t* rgba, int w, int h);
    void          enforce_vram_budget();

    ID3D11Device*                               device_     = nullptr;
    void*                                       wicFactory_ = nullptr;  // IWICImagingFactory*
    uint64_t                                    lruSeq_     = 0;
    std::unordered_map<std::string, CacheEntry> cache_;
};

}  // namespace sf
