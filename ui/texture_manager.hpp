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
    static constexpr size_t kMaxUnpinnedVramBytes = 16ULL * 1024ULL * 1024ULL;  // Limite de 16 MB para PCs fracos / iGPUs

    TextureManager() = default;
    ~TextureManager();

    void init(ID3D11Device* device);
    void shutdown();

    // Carrega PNG/JPG/BMP/ICO via WIC com redução automática de tamanho (amigável a pouca VRAM) e descarte LRU para artes grandes
    LoadedTexture get_or_load_image(const std::filesystem::path& filePath,
                                    int maxDimW = 1280,
                                    int maxDimH = 720,
                                    bool pinInCache = false);

    // Extrai o ícone de aplicativo Win32 32x32 de qualquer .exe via SHGetFileInfoW + WIC (fixado, pequeno, ~4 KB cada)
    LoadedTexture get_or_load_exe_icon(const std::filesystem::path& exePath);

    // Tira do cache todas as texturas hero/logo não fixadas (chamado ao minimizar ou ao iniciar um jogo para liberar VRAM).
    // A liberação de fato fica para end_frame(): a lista de desenho do quadro atual ainda pode apontar para elas.
    void evict_large_textures();

    // Chamado depois do Present: libera as texturas que saíram do cache durante o quadro
    void end_frame();

    size_t unpinned_vram_bytes() const;
    size_t total_vram_bytes() const;
    size_t cached_texture_count() const { return cache_.size(); }

    // Cálculo puro de redução de tamanho que preserva a proporção (nunca amplia)
    static std::pair<int, int> compute_scaled_dimensions(int srcW, int srcH, int maxW, int maxH);

    // Localiza as pastas librarycache do Steam + o cache local de arte do SplitForge
    static std::vector<std::filesystem::path> discover_steam_cache_dirs();

    // Encontra a arte oficial do Steam (banner hero, logo transparente, header e ícone) de um AppID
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
    void          release_later(ID3D11ShaderResourceView*& srv);

    ID3D11Device*                               device_     = nullptr;
    void*                                       wicFactory_ = nullptr;  // IWICImagingFactory*
    uint64_t                                    lruSeq_     = 0;
    std::unordered_map<std::string, CacheEntry> cache_;
    std::vector<ID3D11ShaderResourceView*>      pendingRelease_;  // Saíram do cache neste quadro
};

}  // namespace sf
