#include "ui/texture_manager.hpp"

#include "shared/utf8_util.hpp"

#include <objbase.h>
#include <shellapi.h>
#include <wincodec.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace sf {

namespace fs = std::filesystem;

namespace {

const CLSID kClsidWicImagingFactory = {
    0xCACAF262, 0x9370, 0x4615, {0xA1, 0x3B, 0x9F, 0x55, 0x39, 0xDA, 0x4C, 0x0A}};
const IID kIidIWicImagingFactory = {
    0xEC5EC8A9, 0xC395, 0x4314, {0x9C, 0x77, 0x54, 0xD7, 0xA9, 0x35, 0xFF, 0x70}};
const GUID kWicPixelFormat32bppRGBA = {
    0xF5C7AD2D, 0x6A8D, 0x43DD, {0xA7, 0xA8, 0xA2, 0x99, 0x35, 0x26, 0x1A, 0xE9}};

}  // namespace

std::pair<int, int> TextureManager::compute_scaled_dimensions(int srcW, int srcH, int maxW, int maxH) {
    if (srcW <= 0 || srcH <= 0) return {0, 0};
    if (maxW <= 0 || maxH <= 0) return {srcW, srcH};
    if (srcW <= maxW && srcH <= maxH) return {srcW, srcH};
    const double sx = static_cast<double>(maxW) / static_cast<double>(srcW);
    const double sy = static_cast<double>(maxH) / static_cast<double>(srcH);
    const double scale = std::min(sx, sy);
    const int outW = std::max(1, static_cast<int>(std::lround(static_cast<double>(srcW) * scale)));
    const int outH = std::max(1, static_cast<int>(std::lround(static_cast<double>(srcH) * scale)));
    return {outW, outH};
}

TextureManager::~TextureManager() {
    shutdown();
}

void TextureManager::init(ID3D11Device* device) {
    shutdown();
    device_ = device;
    IWICImagingFactory* factory = nullptr;
    if (SUCCEEDED(CoCreateInstance(
            kClsidWicImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
            kIidIWicImagingFactory, reinterpret_cast<void**>(&factory))) && factory) {
        wicFactory_ = factory;
    }
}

void TextureManager::shutdown() {
    end_frame();
    for (auto& [k, entry] : cache_) {
        if (entry.tex.srv) {
            entry.tex.srv->Release();
            entry.tex.srv = nullptr;
        }
    }
    cache_.clear();
    lruSeq_ = 0;
    if (wicFactory_) {
        reinterpret_cast<IWICImagingFactory*>(wicFactory_)->Release();
        wicFactory_ = nullptr;
    }
    device_ = nullptr;
}

void TextureManager::release_later(ID3D11ShaderResourceView*& srv) {
    if (srv) pendingRelease_.push_back(srv);
    srv = nullptr;
}

void TextureManager::end_frame() {
    for (ID3D11ShaderResourceView* srv : pendingRelease_) srv->Release();
    pendingRelease_.clear();
}

void TextureManager::evict_large_textures() {
    for (auto it = cache_.begin(); it != cache_.end(); ) {
        if (!it->second.pinned) {
            release_later(it->second.tex.srv);
            it = cache_.erase(it);
        } else {
            ++it;
        }
    }
}

size_t TextureManager::unpinned_vram_bytes() const {
    size_t sum = 0;
    for (const auto& [k, e] : cache_) {
        if (!e.pinned && e.tex.valid()) sum += e.vramBytes;
    }
    return sum;
}

size_t TextureManager::total_vram_bytes() const {
    size_t sum = 0;
    for (const auto& [k, e] : cache_) {
        if (e.tex.valid()) sum += e.vramBytes;
    }
    return sum;
}

void TextureManager::enforce_vram_budget() {
    while (true) {
        size_t unpinnedCount = 0;
        size_t unpinnedBytes = 0;
        std::string oldestKey;
        uint64_t oldestSeq = UINT64_MAX;

        for (const auto& [k, e] : cache_) {
            if (e.pinned || !e.tex.valid()) continue;
            ++unpinnedCount;
            unpinnedBytes += e.vramBytes;
            if (e.lastUsedSeq < oldestSeq) {
                oldestSeq = e.lastUsedSeq;
                oldestKey = k;
            }
        }

        // Mantém pelo menos as 2 texturas grandes usadas mais recentemente (ex.: hero + logo do jogo atual!)
        if (unpinnedCount <= 2) break;
        if (unpinnedCount <= kMaxUnpinnedTextures && unpinnedBytes <= kMaxUnpinnedVramBytes) break;
        if (oldestKey.empty()) break;

        auto it = cache_.find(oldestKey);
        if (it == cache_.end()) break;
        release_later(it->second.tex.srv);  // o quadro atual pode já ter desenhado com ela
        cache_.erase(it);
    }
}

LoadedTexture TextureManager::create_d3d_texture_rgba(const uint8_t* rgba, int w, int h) {
    LoadedTexture out{};
    if (!device_ || !rgba || w <= 0 || h <= 0) return out;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width            = static_cast<UINT>(w);
    desc.Height           = static_cast<UINT>(h);
    desc.MipLevels        = 1;
    desc.ArraySize        = 1;
    desc.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage            = D3D11_USAGE_IMMUTABLE;  // Textura de GPU imutável usa menos memória de staging do driver
    desc.BindFlags        = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initData{};
    initData.pSysMem     = rgba;
    initData.SysMemPitch = static_cast<UINT>(w * 4);

    ID3D11Texture2D* tex2d = nullptr;
    if (FAILED(device_->CreateTexture2D(&desc, &initData, &tex2d)) || !tex2d) {
        return out;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format                    = desc.Format;
    srvDesc.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels       = 1;
    srvDesc.Texture2D.MostDetailedMip = 0;

    ID3D11ShaderResourceView* srv = nullptr;
    const HRESULT hr = device_->CreateShaderResourceView(tex2d, &srvDesc, &srv);
    tex2d->Release();
    if (FAILED(hr) || !srv) return out;

    out.srv    = srv;
    out.width  = w;
    out.height = h;
    return out;
}

LoadedTexture TextureManager::get_or_load_image(const fs::path& filePath, int maxDimW, int maxDimH, bool pinInCache) {
    if (filePath.empty() || !device_ || !wicFactory_) return {};
    const std::string key = "img:" + to_lower_ascii(wide_to_utf8(filePath.wstring()));
    if (auto it = cache_.find(key); it != cache_.end()) {
        it->second.lastUsedSeq = ++lruSeq_;
        if (pinInCache) it->second.pinned = true;
        return it->second.tex;
    }

    LoadedTexture result{};
    auto* factory = reinterpret_cast<IWICImagingFactory*>(wicFactory_);

    IWICBitmapDecoder* decoder = nullptr;
    if (SUCCEEDED(factory->CreateDecoderFromFilename(
            filePath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) && decoder) {
        UINT frameCount = 1;
        if (FAILED(decoder->GetFrameCount(&frameCount)) || frameCount == 0) frameCount = 1;

        // Arquivos .ico com vários quadros costumam ter 16x16 no quadro 0 e 48x48/256x256 nos seguintes — escolhe o mais nítido!
        UINT bestIndex = 0;
        uint64_t bestArea = 0;
        if (frameCount > 1) {
            for (UINT fi = 0; fi < frameCount && fi < 16; ++fi) {
                IWICBitmapFrameDecode* probe = nullptr;
                if (SUCCEEDED(decoder->GetFrame(fi, &probe)) && probe) {
                    UINT pw = 0, ph = 0;
                    if (SUCCEEDED(probe->GetSize(&pw, &ph)) && pw > 0 && ph > 0 && pw <= 4096 && ph <= 4096) {
                        const uint64_t area = static_cast<uint64_t>(pw) * ph;
                        if (area > bestArea) {
                            bestArea  = area;
                            bestIndex = fi;
                        }
                    }
                    probe->Release();
                }
            }
        }

        IWICBitmapFrameDecode* frame = nullptr;
        if (SUCCEEDED(decoder->GetFrame(bestIndex, &frame)) && frame) {
            UINT w = 0, h = 0;
            if (SUCCEEDED(frame->GetSize(&w, &h)) && w > 0 && h > 0 && w <= 8192 && h <= 8192) {
                const auto [dstW, dstH] = compute_scaled_dimensions(
                    static_cast<int>(w), static_cast<int>(h), maxDimW, maxDimH);

                IWICBitmapSource* srcForConv = frame;
                IWICBitmapScaler* scaler     = nullptr;
                if ((dstW != static_cast<int>(w) || dstH != static_cast<int>(h)) &&
                    SUCCEEDED(factory->CreateBitmapScaler(&scaler)) && scaler) {
                    if (SUCCEEDED(scaler->Initialize(
                            frame, static_cast<UINT>(dstW), static_cast<UINT>(dstH),
                            WICBitmapInterpolationModeLinear))) {
                        srcForConv = scaler;
                        w = static_cast<UINT>(dstW);
                        h = static_cast<UINT>(dstH);
                    } else {
                        scaler->Release();
                        scaler = nullptr;
                    }
                }

                IWICFormatConverter* conv = nullptr;
                if (SUCCEEDED(factory->CreateFormatConverter(&conv)) && conv) {
                    if (SUCCEEDED(conv->Initialize(srcForConv, kWicPixelFormat32bppRGBA,
                                                   WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                        std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 4);
                        if (SUCCEEDED(conv->CopyPixels(nullptr, w * 4, static_cast<UINT>(pixels.size()), pixels.data()))) {
                            result = create_d3d_texture_rgba(pixels.data(), static_cast<int>(w), static_cast<int>(h));
                        }
                    }
                    conv->Release();
                }
                if (scaler) scaler->Release();
            }
            frame->Release();
        }
        decoder->Release();
    }

    CacheEntry ce{};
    ce.tex         = result;
    ce.pinned      = pinInCache || !result.valid();  // Entradas negativas têm 0 byte de VRAM; fixa para não tentar o disco de novo
    ce.lastUsedSeq = ++lruSeq_;
    ce.vramBytes   = result.valid() ? static_cast<size_t>(result.width) * static_cast<size_t>(result.height) * 4u : 0u;
    cache_[key]    = ce;

    if (!ce.pinned && result.valid()) {
        enforce_vram_budget();
    }
    return result;
}

LoadedTexture TextureManager::get_or_load_exe_icon(const fs::path& exePath) {
    if (exePath.empty() || !device_ || !wicFactory_) return {};
    const std::string key = "ico:" + to_lower_ascii(wide_to_utf8(exePath.wstring()));
    if (auto it = cache_.find(key); it != cache_.end()) {
        it->second.lastUsedSeq = ++lruSeq_;
        return it->second.tex;
    }

    LoadedTexture result{};
    SHFILEINFOW sfi{};
    if (SHGetFileInfoW(exePath.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) && sfi.hIcon) {
        auto* factory = reinterpret_cast<IWICImagingFactory*>(wicFactory_);
        IWICBitmap* wicBmp = nullptr;
        if (SUCCEEDED(factory->CreateBitmapFromHICON(sfi.hIcon, &wicBmp)) && wicBmp) {
            UINT w = 0, h = 0;
            if (SUCCEEDED(wicBmp->GetSize(&w, &h)) && w > 0 && h > 0) {
                IWICFormatConverter* conv = nullptr;
                if (SUCCEEDED(factory->CreateFormatConverter(&conv)) && conv) {
                    if (SUCCEEDED(conv->Initialize(wicBmp, kWicPixelFormat32bppRGBA,
                                                   WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                        std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 4);
                        if (SUCCEEDED(conv->CopyPixels(nullptr, w * 4, static_cast<UINT>(pixels.size()), pixels.data()))) {
                            result = create_d3d_texture_rgba(pixels.data(), static_cast<int>(w), static_cast<int>(h));
                        }
                    }
                    conv->Release();
                }
            }
            wicBmp->Release();
        }
        DestroyIcon(sfi.hIcon);
    }

    CacheEntry ce{};
    ce.tex         = result;
    ce.pinned      = true;  // Ícone 32x32 = 4 KB de VRAM
    ce.lastUsedSeq = ++lruSeq_;
    ce.vramBytes   = result.valid() ? static_cast<size_t>(result.width) * static_cast<size_t>(result.height) * 4u : 0u;
    cache_[key]    = ce;
    return result;
}

std::vector<fs::path> TextureManager::discover_steam_cache_dirs() {
    return sf::discover_steam_cache_dirs();
}

GameArtPaths TextureManager::find_steam_art(uint32_t steamAppId, const std::vector<fs::path>& cacheDirs) {
    return sf::find_steam_art(steamAppId, cacheDirs, true);
}

}  // namespace sf
