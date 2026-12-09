#include "core/retrobat/retrobat_sync.hpp"

#include "core/diagnostics/logger.hpp"
#include "core/library/game_art.hpp"
#include "shared/utf8_util.hpp"

#include <cstring>
#include <nlohmann/json.hpp>
#include <objbase.h>
#include <shellapi.h>
#include <wincodec.h>
#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

namespace sf {

namespace fs = std::filesystem;

namespace {

constexpr int kRetroBatArtVer = 2;

const CLSID kClsidWicFactory = {
    0xCACAF262, 0x9370, 0x4615, {0xA1, 0x3B, 0x9F, 0x55, 0x39, 0xDA, 0x4C, 0x0A}};
const IID kIidWicFactory = {
    0xEC5EC8A9, 0xC395, 0x4314, {0x9C, 0x77, 0x54, 0xD7, 0xA9, 0x35, 0xFF, 0x70}};
const GUID kWicFmt32bppRGBA = {
    0xF5C7AD2D, 0x6A8D, 0x43DD, {0xA7, 0xA8, 0xA2, 0x99, 0x35, 0x26, 0x1A, 0xE9}};
const GUID kWicFmt24bppBGR = {
    0x6FDDC324, 0x4E03, 0x4BFE, {0xB1, 0x85, 0x3D, 0x77, 0x76, 0x8D, 0xC9, 0x0C}};
const GUID kWicContainerPng = {
    0x1B7CFAF4, 0x713F, 0x473C, {0xBB, 0xCD, 0x61, 0x37, 0x42, 0x5F, 0xAE, 0xAF}};
const GUID kWicContainerJpeg = {
    0x19E4A5AA, 0x5662, 0x4FC5, {0xA0, 0xC0, 0x17, 0x58, 0x02, 0x8E, 0x10, 0x57}};

struct RgbaImage {
    int                  w = 0;
    int                  h = 0;
    std::vector<uint8_t> px;  // w * h * 4 (R, G, B, A)
    bool valid() const { return w > 0 && h > 0 && px.size() == static_cast<size_t>(w) * static_cast<size_t>(h) * 4u; }
};

struct ScopedComInit {
    bool didInit = false;
    ScopedComInit() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        didInit = (hr == S_OK || hr == S_FALSE);
    }
    ~ScopedComInit() {
        if (didInit) CoUninitialize();
    }
};

IWICImagingFactory* create_wic_factory() {
    IWICImagingFactory* f = nullptr;
    if (SUCCEEDED(CoCreateInstance(kClsidWicFactory, nullptr, CLSCTX_INPROC_SERVER,
                                   kIidWicFactory, reinterpret_cast<void**>(&f)))) {
        return f;
    }
    return nullptr;
}

bool decode_image_rgba(IWICImagingFactory* factory, const fs::path& srcPath, RgbaImage& out) {
    out = RgbaImage{};
    if (!factory || srcPath.empty()) return false;

    IWICBitmapDecoder* dec = nullptr;
    if (FAILED(factory->CreateDecoderFromFilename(
            srcPath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) || !dec) {
        return false;
    }

    bool ok = false;
    IWICBitmapFrameDecode* frame = nullptr;
    if (SUCCEEDED(dec->GetFrame(0, &frame)) && frame) {
        UINT w = 0, h = 0;
        if (SUCCEEDED(frame->GetSize(&w, &h)) && w > 0 && h > 0 && w <= 8192 && h <= 8192) {
            IWICFormatConverter* conv = nullptr;
            if (SUCCEEDED(factory->CreateFormatConverter(&conv)) && conv) {
                if (SUCCEEDED(conv->Initialize(frame, kWicFmt32bppRGBA,
                                               WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                    out.w = static_cast<int>(w);
                    out.h = static_cast<int>(h);
                    out.px.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
                    ok = SUCCEEDED(conv->CopyPixels(nullptr, w * 4u, static_cast<UINT>(out.px.size()), out.px.data()));
                }
                conv->Release();
            }
        }
        frame->Release();
    }
    dec->Release();
    if (!ok) out = RgbaImage{};
    return ok;
}

bool encode_image_file(IWICImagingFactory* factory, const RgbaImage& img, const fs::path& dstPath, bool asPng) {
    if (!factory || !img.valid() || dstPath.empty()) return false;
    std::error_code ec;
    fs::create_directories(dstPath.parent_path(), ec);
    const fs::path tmpPath = dstPath.wstring() + L".tmp";

    IWICStream* stream = nullptr;
    if (FAILED(factory->CreateStream(&stream)) || !stream) return false;

    bool ok = false;
    if (SUCCEEDED(stream->InitializeFromFilename(tmpPath.c_str(), GENERIC_WRITE))) {
        IWICBitmapEncoder* enc = nullptr;
        if (SUCCEEDED(factory->CreateEncoder(asPng ? kWicContainerPng : kWicContainerJpeg, nullptr, &enc)) && enc) {
            if (SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache))) {
                IWICBitmapFrameEncode* frame = nullptr;
                IPropertyBag2* props = nullptr;
                if (SUCCEEDED(enc->CreateNewFrame(&frame, &props)) && frame) {
                    if (SUCCEEDED(frame->Initialize(props))) {
                        frame->SetSize(static_cast<UINT>(img.w), static_cast<UINT>(img.h));
                        WICPixelFormatGUID pixFmt = asPng ? kWicFmt32bppRGBA : kWicFmt24bppBGR;
                        frame->SetPixelFormat(&pixFmt);

                        if (asPng) {
                            ok = SUCCEEDED(frame->WritePixels(
                                     static_cast<UINT>(img.h),
                                     static_cast<UINT>(img.w * 4),
                                     static_cast<UINT>(img.px.size()),
                                     const_cast<BYTE*>(img.px.data()))) &&
                                 SUCCEEDED(frame->Commit()) &&
                                 SUCCEEDED(enc->Commit());
                        } else {
                            // Converte RGBA -> BGR 24bpp (stride da linha alinhado em DWORD) para o encoder JPEG
                            const size_t stride = (static_cast<size_t>(img.w) * 3u + 3u) & ~static_cast<size_t>(3u);
                            std::vector<uint8_t> bgr(stride * static_cast<size_t>(img.h), 0);
                            for (int y = 0; y < img.h; ++y) {
                                const uint8_t* srcRow = img.px.data() + static_cast<size_t>(y) * img.w * 4u;
                                uint8_t* dstRow       = bgr.data() + static_cast<size_t>(y) * stride;
                                for (int x = 0; x < img.w; ++x) {
                                    dstRow[x * 3 + 0] = srcRow[x * 4 + 2];  // B
                                    dstRow[x * 3 + 1] = srcRow[x * 4 + 1];  // G
                                    dstRow[x * 3 + 2] = srcRow[x * 4 + 0];  // R
                                }
                            }
                            ok = SUCCEEDED(frame->WritePixels(
                                     static_cast<UINT>(img.h),
                                     static_cast<UINT>(stride),
                                     static_cast<UINT>(bgr.size()),
                                     bgr.data())) &&
                                 SUCCEEDED(frame->Commit()) &&
                                 SUCCEEDED(enc->Commit());
                        }
                    }
                    if (props) props->Release();
                    frame->Release();
                }
            }
            enc->Release();
        }
    }
    stream->Release();

    if (ok) {
        if (!MoveFileExW(tmpPath.c_str(), dstPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            fs::remove(tmpPath, ec);
            ok = false;
        }
    } else {
        fs::remove(tmpPath, ec);
    }
    return ok;
}

RgbaImage resize_bilinear(const RgbaImage& src, int dstW, int dstH) {
    RgbaImage out;
    if (!src.valid() || dstW <= 0 || dstH <= 0) return out;
    if (src.w == dstW && src.h == dstH) return src;
    out.w = dstW;
    out.h = dstH;
    out.px.resize(static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 4u);

    const float scaleX = static_cast<float>(src.w) / static_cast<float>(dstW);
    const float scaleY = static_cast<float>(src.h) / static_cast<float>(dstH);

    for (int y = 0; y < dstH; ++y) {
        const float sy = (static_cast<float>(y) + 0.5f) * scaleY - 0.5f;
        const int y0   = std::clamp(static_cast<int>(std::floor(sy)), 0, src.h - 1);
        const int y1   = std::min(y0 + 1, src.h - 1);
        const float fy = std::clamp(sy - static_cast<float>(y0), 0.0f, 1.0f);

        for (int x = 0; x < dstW; ++x) {
            const float sx = (static_cast<float>(x) + 0.5f) * scaleX - 0.5f;
            const int x0   = std::clamp(static_cast<int>(std::floor(sx)), 0, src.w - 1);
            const int x1   = std::min(x0 + 1, src.w - 1);
            const float fx = std::clamp(sx - static_cast<float>(x0), 0.0f, 1.0f);

            const uint8_t* p00 = src.px.data() + (static_cast<size_t>(y0) * src.w + x0) * 4u;
            const uint8_t* p10 = src.px.data() + (static_cast<size_t>(y0) * src.w + x1) * 4u;
            const uint8_t* p01 = src.px.data() + (static_cast<size_t>(y1) * src.w + x0) * 4u;
            const uint8_t* p11 = src.px.data() + (static_cast<size_t>(y1) * src.w + x1) * 4u;

            uint8_t* dst = out.px.data() + (static_cast<size_t>(y) * dstW + x) * 4u;
            for (int c = 0; c < 4; ++c) {
                const float top = p00[c] * (1.0f - fx) + p10[c] * fx;
                const float bot = p01[c] * (1.0f - fx) + p11[c] * fx;
                const float val = top * (1.0f - fy) + bot * fy;
                dst[c] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(val)), 0, 255));
            }
        }
    }
    return out;
}

// Corta as bordas transparentes do logo.png do Steam para TODO logo de jogo ficar justo, grande e bem no centro!
RgbaImage trim_logo_alpha(const RgbaImage& src, int maxOutW = 640, int maxOutH = 360) {
    if (!src.valid()) return {};
    int minX = src.w, minY = src.h, maxX = -1, maxY = -1;
    for (int y = 0; y < src.h; ++y) {
        const uint8_t* row = src.px.data() + static_cast<size_t>(y) * src.w * 4u;
        for (int x = 0; x < src.w; ++x) {
            if (row[x * 4 + 3] > 16) {
                if (x < minX) minX = x;
                if (x > maxX) maxX = x;
                if (y < minY) minY = y;
                if (y > maxY) maxY = y;
            }
        }
    }
    if (maxX < minX || maxY < minY) return src;

    const int bw   = maxX - minX + 1;
    const int bh   = maxY - minY + 1;
    const int padX = std::max(4, bw / 24);
    const int padY = std::max(4, bh / 24);

    RgbaImage cropped;
    cropped.w = bw + padX * 2;
    cropped.h = bh + padY * 2;
    cropped.px.assign(static_cast<size_t>(cropped.w) * static_cast<size_t>(cropped.h) * 4u, 0);

    for (int y = 0; y < bh; ++y) {
        const uint8_t* srcRow = src.px.data() + (static_cast<size_t>(minY + y) * src.w + minX) * 4u;
        uint8_t* dstRow       = cropped.px.data() + (static_cast<size_t>(padY + y) * cropped.w + padX) * 4u;
        std::memcpy(dstRow, srcRow, static_cast<size_t>(bw) * 4u);
    }

    if (cropped.w > maxOutW || cropped.h > maxOutH) {
        const double sx = static_cast<double>(maxOutW) / cropped.w;
        const double sy = static_cast<double>(maxOutH) / cropped.h;
        const double sc = std::min(sx, sy);
        const int nw = std::max(1, static_cast<int>(std::lround(cropped.w * sc)));
        const int nh = std::max(1, static_cast<int>(std::lround(cropped.h * sc)));
        return resize_bilinear(cropped, nw, nh);
    }
    return cropped;
}

RgbaImage crop_cover_square(const RgbaImage& src, int targetSz, float verticalBias = 0.5f) {
    if (!src.valid() || targetSz <= 0) return {};
    const int side = std::min(src.w, src.h);
    const int sx   = std::max(0, (src.w - side) / 2);
    const int sy   = std::clamp(static_cast<int>(std::lround((src.h - side) * verticalBias)), 0, std::max(0, src.h - side));

    RgbaImage sq;
    sq.w = side;
    sq.h = side;
    sq.px.resize(static_cast<size_t>(side) * static_cast<size_t>(side) * 4u);
    for (int y = 0; y < side; ++y) {
        const uint8_t* sr = src.px.data() + (static_cast<size_t>(sy + y) * src.w + sx) * 4u;
        uint8_t* dr       = sq.px.data() + static_cast<size_t>(y) * side * 4u;
        std::memcpy(dr, sr, static_cast<size_t>(side) * 4u);
    }
    return resize_bilinear(sq, targetSz, targetSz);
}

void alpha_blit(RgbaImage& dst, const RgbaImage& src, int dstX, int dstY) {
    if (!dst.valid() || !src.valid()) return;
    for (int y = 0; y < src.h; ++y) {
        const int ty = dstY + y;
        if (ty < 0 || ty >= dst.h) continue;
        for (int x = 0; x < src.w; ++x) {
            const int tx = dstX + x;
            if (tx < 0 || tx >= dst.w) continue;
            const uint8_t* sp = src.px.data() + (static_cast<size_t>(y) * src.w + x) * 4u;
            const float a     = sp[3] / 255.0f;
            if (a <= 0.004f) continue;
            uint8_t* dp       = dst.px.data() + (static_cast<size_t>(ty) * dst.w + tx) * 4u;
            const float invA  = 1.0f - a;
            dp[0] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(sp[0] * a + dp[0] * invA)), 0, 255));
            dp[1] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(sp[1] * a + dp[1] * invA)), 0, 255));
            dp[2] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(sp[2] * a + dp[2] * invA)), 0, 255));
            dp[3] = 255;
        }
    }
}

void apply_bottom_vignette(RgbaImage& img) {
    if (!img.valid()) return;
    for (int y = 0; y < img.h; ++y) {
        const float yf = static_cast<float>(y) / static_cast<float>(img.h);
        float darken = 0.0f;
        if (yf < 0.16f) {
            darken = (0.16f - yf) / 0.16f * 0.22f;
        } else if (yf > 0.40f) {
            const float t = (yf - 0.40f) / 0.60f;
            darken = t * t * 0.78f;
        }
        if (darken <= 0.002f) continue;
        const float keep = 1.0f - darken;
        uint8_t* row = img.px.data() + static_cast<size_t>(y) * img.w * 4u;
        for (int x = 0; x < img.w; ++x) {
            row[x * 4 + 0] = static_cast<uint8_t>(row[x * 4 + 0] * keep + 10.0f * darken);
            row[x * 4 + 1] = static_cast<uint8_t>(row[x * 4 + 1] * keep + 12.0f * darken);
            row[x * 4 + 2] = static_cast<uint8_t>(row[x * 4 + 2] * keep + 17.0f * darken);
        }
    }
}

// Renderiza um card tipográfico limpo de 600x600 em grafite forjado (com ícone opcional do exe) para jogos externos e itens utilitários
bool render_clean_text_card_jpg(IWICImagingFactory* factory,
                                const std::string& titleUtf8,
                                const std::string& subtitleUtf8,
                                const fs::path& exeIconPath,
                                const fs::path& dstJpg) {
    if (!factory || dstJpg.empty()) return false;
    constexpr int kSz = 600;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = kSz;
    bmi.bmiHeader.biHeight      = -kSz;  // de cima para baixo
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC memDc  = CreateCompatibleDC(nullptr);
    HBITMAP hBmp = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!hBmp || !bits) {
        if (hBmp) DeleteObject(hBmp);
        if (memDc) DeleteDC(memDc);
        return false;
    }
    HGDIOBJ oldBmp = SelectObject(memDc, hBmp);

    // Preenche o fundo em degradê grafite escuro direto nos pixels BGRA
    auto* bgra = reinterpret_cast<uint8_t*>(bits);
    for (int y = 0; y < kSz; ++y) {
        const float t = static_cast<float>(y) / static_cast<float>(kSz);
        const uint8_t r = static_cast<uint8_t>(22 + t * 14);
        const uint8_t g = static_cast<uint8_t>(26 + t * 14);
        const uint8_t b = static_cast<uint8_t>(35 + t * 16);
        uint8_t* row = bgra + static_cast<size_t>(y) * kSz * 4u;
        for (int x = 0; x < kSz; ++x) {
            row[x * 4 + 0] = b;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = r;
            row[x * 4 + 3] = 255;
        }
    }

    // Barras de destaque em cobre forjado nítidas no topo e na base
    HBRUSH copperBr = CreateSolidBrush(RGB(234, 126, 46));
    RECT topBar{0, 0, kSz, 10};
    FillRect(memDc, &topBar, copperBr);
    RECT midRule{180, 468, kSz - 180, 474};
    FillRect(memDc, &midRule, copperBr);
    DeleteObject(copperBr);

    // Ícone opcional do .exe real do jogo centralizado acima do título (para jogos externos como Card Wars)
    int titleTop = 180;
    if (!exeIconPath.empty()) {
        SHFILEINFOW sfi{};
        if (SHGetFileInfoW(exeIconPath.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) && sfi.hIcon) {
            DrawIconEx(memDc, (kSz - 112) / 2, 112, sfi.hIcon, 112, 112, 0, nullptr, DI_NORMAL);
            DestroyIcon(sfi.hIcon);
            titleTop = 260;
        }
    }

    SetBkMode(memDc, TRANSPARENT);
    HFONT titleFont = CreateFontW(
        -56, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    HFONT subFont = CreateFontW(
        -26, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

    const std::wstring wTitle = utf8_to_wide(titleUtf8);
    const std::wstring wSub   = utf8_to_wide(subtitleUtf8);

    HGDIOBJ oldFont = SelectObject(memDc, titleFont);
    RECT trShadow{46, titleTop + 3, kSz - 42, 456};
    SetTextColor(memDc, RGB(6, 8, 12));
    DrawTextW(memDc, wTitle.c_str(), -1, &trShadow, DT_CENTER | DT_WORDBREAK | DT_VCENTER);
    RECT trMain{44, titleTop, kSz - 44, 454};
    SetTextColor(memDc, RGB(244, 247, 252));
    DrawTextW(memDc, wTitle.c_str(), -1, &trMain, DT_CENTER | DT_WORDBREAK | DT_VCENTER);

    SelectObject(memDc, subFont);
    RECT sr{44, 492, kSz - 44, 560};
    SetTextColor(memDc, RGB(234, 136, 62));
    DrawTextW(memDc, wSub.c_str(), -1, &sr, DT_CENTER | DT_SINGLELINE | DT_VCENTER);

    SelectObject(memDc, oldFont);
    DeleteObject(titleFont);
    DeleteObject(subFont);
    GdiFlush();

    RgbaImage img;
    img.w = kSz;
    img.h = kSz;
    img.px.resize(static_cast<size_t>(kSz) * kSz * 4u);
    for (int i = 0; i < kSz * kSz; ++i) {
        img.px[i * 4 + 0] = bgra[i * 4 + 2];  // R
        img.px[i * 4 + 1] = bgra[i * 4 + 1];  // G
        img.px[i * 4 + 2] = bgra[i * 4 + 0];  // B
        img.px[i * 4 + 3] = 255;
    }

    SelectObject(memDc, oldBmp);
    DeleteObject(hBmp);
    DeleteDC(memDc);

    return encode_image_file(factory, img, dstJpg, /*asPng=*/false);
}

// Compõe uma capa quadrada 600x600 caprichada (fundo hero/capsule + logo centralizado com alfa aparado)
// E salva o PNG transparente do logo com alfa aparado para o <marquee>!
bool build_steam_game_retrobat_art(IWICImagingFactory* factory,
                                   const GameArtPaths& art,
                                   const fs::path& dstTileJpg,
                                   const fs::path& dstMarqueePng,
                                   const fs::path& dstThumbJpg,
                                   bool forceRegen,
                                   bool& outHasTile,
                                   bool& outHasMarquee,
                                   bool& outHasThumb) {
    outHasTile    = false;
    outHasMarquee = false;
    outHasThumb   = false;
    std::error_code ec;

    if (!forceRegen && fs::is_regular_file(dstTileJpg, ec) && fs::file_size(dstTileJpg, ec) >= 512) {
        outHasTile    = true;
        outHasMarquee = fs::is_regular_file(dstMarqueePng, ec) && fs::file_size(dstMarqueePng, ec) >= 128;
        outHasThumb   = fs::is_regular_file(dstThumbJpg, ec) && fs::file_size(dstThumbJpg, ec) >= 512;
        return true;
    }

    RgbaImage trimmedLogo;
    if (factory && !art.logoPath.empty()) {
        RgbaImage rawLogo;
        if (decode_image_rgba(factory, art.logoPath, rawLogo)) {
            trimmedLogo = trim_logo_alpha(rawLogo, 640, 340);
            if (trimmedLogo.valid() && encode_image_file(factory, trimmedLogo, dstMarqueePng, /*asPng=*/true)) {
                outHasMarquee = true;
            }
        }
    }

    // 1. Compõe o card de capa quadrado 600x600 para es-theme-carbon Icons/Tiles/Detailed e ARTFLIX (NENHUM título cortado!)
    constexpr int kTileSz = 600;
    RgbaImage tile;
    if (factory) {
        if (trimmedLogo.valid() && (!art.heroPath.empty() || !art.capsulePath.empty() || !art.headerPath.empty())) {
            const fs::path bgSrc = !art.heroPath.empty()
                                       ? art.heroPath
                                       : (!art.capsulePath.empty() ? art.capsulePath : art.headerPath);
            RgbaImage bgRaw;
            if (decode_image_rgba(factory, bgSrc, bgRaw)) {
                tile = crop_cover_square(bgRaw, kTileSz, 0.35f);
                apply_bottom_vignette(tile);

                // Escala o logo oficial aparado do jogo dentro da zona central segura (máx. 80% da largura, 38% da altura)
                const double sx = 480.0 / static_cast<double>(trimmedLogo.w);
                const double sy = 228.0 / static_cast<double>(trimmedLogo.h);
                const double sc = std::min(sx, sy);
                const int lw = std::max(1, static_cast<int>(std::lround(trimmedLogo.w * sc)));
                const int lh = std::max(1, static_cast<int>(std::lround(trimmedLogo.h * sc)));
                RgbaImage scaledLogo = resize_bilinear(trimmedLogo, lw, lh);

                const int lx = (kTileSz - lw) / 2;
                const int ly = std::clamp(432 - lh / 2, 180, kTileSz - 36 - lh);
                alpha_blit(tile, scaledLogo, lx, ly);
            }
        } else if (!art.capsulePath.empty()) {
            RgbaImage capRaw;
            if (decode_image_rgba(factory, art.capsulePath, capRaw)) {
                tile = crop_cover_square(capRaw, kTileSz, 0.22f);
            }
        } else if (!art.headerPath.empty()) {
            RgbaImage hdrRaw;
            if (decode_image_rgba(factory, art.headerPath, hdrRaw)) {
                tile = crop_cover_square(hdrRaw, kTileSz, 0.5f);
            }
        }
    }

    if (tile.valid() && encode_image_file(factory, tile, dstTileJpg, /*asPng=*/false)) {
        outHasTile = true;
    }

    // 2. Miniatura: prefere a capsule oficial em retrato 600x900 do Steam se houver; senão reaproveita o tile nítido de 600x600
    if (!art.capsulePath.empty() && fs::is_regular_file(art.capsulePath, ec)) {
        fs::create_directories(dstThumbJpg.parent_path(), ec);
        if (fs::copy_file(art.capsulePath, dstThumbJpg, fs::copy_options::overwrite_existing, ec)) {
            outHasThumb = true;
        }
    }
    if (!outHasThumb && outHasTile) {
        fs::create_directories(dstThumbJpg.parent_path(), ec);
        if (fs::copy_file(dstTileJpg, dstThumbJpg, fs::copy_options::overwrite_existing, ec)) {
            outHasThumb = true;
        }
    }
    return outHasTile || outHasMarquee;
}

std::string get_current_pc_name() {
    wchar_t buf[128]{};
    DWORD len = 128;
    if (GetComputerNameW(buf, &len) && len > 0) {
        return wide_to_utf8(std::wstring(buf, len));
    }
    return "Windows-PC";
}

std::string build_network_summary(const GameEntry& g) {
    if (g.hasPhotonSdk) return "Photon Local + DirectNet";
    if (g.hasSteamStubDrm && !g.hasOnlineFix) {
        return g.hasEosSdk ? "Steam Nativo (EOS / In-Place)" : "Steam Nativo (In-Place)";
    }
    if (!g.steamApiRelPath.empty() && g.steamAppId != 0) return "Steam LAN + DirectNet";
    if (g.hasGalaxySdk) return "GOG / LAN Direta";
    if (g.hasDirectLanSdk) return "LAN Direta + IP Virtual";
    return "LAN Direta / Split-Screen";
}

std::string pretty_engine_name(const std::string& hint) {
    if (hint == "unity")   return "Unity";
    if (hint == "unreal")  return "Unreal Engine";
    if (hint == "source")  return "Source";
    if (hint == "source2") return "Source 2";
    if (hint == "godot")   return "Godot";
    return "PC Windows";
}

struct PreservedGamelistMeta {
    std::string playcount;
    std::string lastplayed;
    std::string gametime;
    std::string favorite;
    std::string rating;
};

std::string extract_xml_tag(const std::string& block, const std::string& tag) {
    const std::string open  = "<" + tag + ">";
    const std::string close = "</" + tag + ">";
    const size_t a = block.find(open);
    if (a == std::string::npos) return {};
    const size_t start = a + open.size();
    const size_t b = block.find(close, start);
    if (b == std::string::npos || b < start) return {};
    return block.substr(start, b - start);
}

// Desfaz as entidades XML básicas (o caminho no gamelist vem escapado: "Tom &amp; Jerry")
std::string xml_unescape_basic(const std::string& s) {
    static const std::pair<const char*, char> kEnt[] = {
        {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}, {"&#39;", '\''}};
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        bool hit = false;
        if (s[i] == '&') {
            for (const auto& [ent, ch] : kEnt) {
                const size_t len = std::char_traits<char>::length(ent);
                if (s.compare(i, len, ent) == 0) {
                    out.push_back(ch);
                    i += len;
                    hit = true;
                    break;
                }
            }
        }
        if (!hit) out.push_back(s[i++]);
    }
    return out;
}

std::map<std::string, PreservedGamelistMeta> parse_existing_gamelist_meta(const fs::path& gamelistPath) {
    std::map<std::string, PreservedGamelistMeta> out;
    std::ifstream ifs(gamelistPath, std::ios::binary);
    if (!ifs) return out;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const std::string xml = oss.str();

    size_t pos = 0;
    while (true) {
        const size_t gStart = xml.find("<game>", pos);
        if (gStart == std::string::npos) break;
        const size_t gEnd = xml.find("</game>", gStart);
        if (gEnd == std::string::npos) break;
        const std::string block = xml.substr(gStart, gEnd - gStart);
        const std::string relPath = xml_unescape_basic(extract_xml_tag(block, "path"));
        if (!relPath.empty()) {
            PreservedGamelistMeta m;
            m.playcount  = extract_xml_tag(block, "playcount");
            m.lastplayed = extract_xml_tag(block, "lastplayed");
            m.gametime   = extract_xml_tag(block, "gametime");
            m.favorite   = extract_xml_tag(block, "favorite");
            m.rating     = extract_xml_tag(block, "rating");
            out[to_lower_ascii(relPath)] = std::move(m);
        }
        pos = gEnd + 7;
    }
    return out;
}

// Mesmo conteúdo byte a byte (só chamado quando os tamanhos já batem)
bool same_file_bytes(const fs::path& a, const fs::path& b) {
    std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
    if (!fa || !fb) return false;
    char ba[65536], bb[65536];
    while (fa && fb) {
        fa.read(ba, sizeof(ba));
        fb.read(bb, sizeof(bb));
        if (fa.gcount() != fb.gcount() || std::memcmp(ba, bb, static_cast<size_t>(fa.gcount())) != 0) return false;
    }
    return fa.eof() && fb.eof();
}

// minBytes > 0 recusa arquivos menores (imagens de capa vazias/quebradas); árvores de runtime copiam qualquer tamanho
bool copy_file_if_changed(const fs::path& src, const fs::path& dst, uintmax_t minBytes = 64) {
    std::error_code ec;
    if (src.empty() || !fs::is_regular_file(src, ec)) return false;
    const auto srcSz = fs::file_size(src, ec);
    if (ec || srcSz < minBytes) return false;

    if (fs::is_regular_file(dst, ec)) {
        // Só o tamanho não basta: um perfil editado ("1920" -> "2560") ou um exe novo podem ter o mesmo tamanho.
        // Arquivos de até 1 MB têm o conteúdo comparado (a data nem sempre muda numa regravação rápida); nos grandes
        // (exe, dll, imagens) mesmo tamanho + mesma data (o copy_file preserva a data) conta como sincronizado.
        const auto dstSz = fs::file_size(dst, ec);
        if (!ec && dstSz == srcSz) {
            if (srcSz <= 1024 * 1024) {
                if (same_file_bytes(src, dst)) return true;
            } else {
                std::error_code e1, e2;
                const auto ts = fs::last_write_time(src, e1);
                const auto td = fs::last_write_time(dst, e2);
                if (!e1 && !e2 && ts == td) return true;
            }
        }
    }
    fs::create_directories(dst.parent_path(), ec);
    return fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
}

void copy_directory_tree_overwrite(const fs::path& srcDir, const fs::path& dstDir) {
    std::error_code ec;
    if (!fs::is_directory(srcDir, ec)) return;
    fs::create_directories(dstDir, ec);
    for (const auto& entry : fs::recursive_directory_iterator(srcDir, fs::directory_options::skip_permission_denied, ec)) {
        const fs::path rel = fs::relative(entry.path(), srcDir, ec);
        if (ec) continue;
        const fs::path target = dstDir / rel;
        if (entry.is_directory(ec)) {
            fs::create_directories(target, ec);
        } else if (entry.is_regular_file(ec)) {
            copy_file_if_changed(entry.path(), target, 0);
        }
    }
}

uint64_t fnv1a_64(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

bool write_text_file_atomic(const fs::path& dest, const std::string& content) {
    std::error_code ec;
    fs::create_directories(dest.parent_path(), ec);
    const fs::path tmp = dest.wstring() + L".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        if (!ofs.good()) return false;
    }
    if (!MoveFileExW(tmp.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

// SVG nítido de dois controles (só paths vetoriais, NENHUMA tag <text> -> renderiza 100% limpo no NanoSVG!)
const char* kSplitForgeControllerSvg = R"SVG(<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 256 160" width="256" height="160">
  <g fill="none" stroke="#E47B2E" stroke-width="7" stroke-linecap="round" stroke-linejoin="round">
    <path d="M52 46 h64 c18 0 30 16 34 38 l4 22 c2 12 -8 22 -19 18 l-21 -12 h-60 l-21 12 c-11 4 -21 -6 -19 -18 l4 -22 c4 -22 16 -38 34 -38 z" fill="#181C24"/>
    <line x1="56" y1="74" x2="56" y2="94"/>
    <line x1="46" y1="84" x2="66" y2="84"/>
    <circle cx="106" cy="76" r="4" fill="#E47B2E"/>
    <circle cx="116" cy="86" r="4" fill="#E47B2E"/>
  </g>
  <g fill="none" stroke="#EBEEF2" stroke-width="7" stroke-linecap="round" stroke-linejoin="round" transform="translate(86, 18)">
    <path d="M52 46 h64 c18 0 30 16 34 38 l4 22 c2 12 -8 22 -19 18 l-21 -12 h-60 l-21 12 c-11 4 -21 -6 -19 -18 l4 -22 c4 -22 16 -38 34 -38 z" fill="#202632"/>
    <line x1="56" y1="74" x2="56" y2="94"/>
    <line x1="46" y1="84" x2="66" y2="84"/>
    <circle cx="106" cy="76" r="4" fill="#EBEEF2"/>
    <circle cx="116" cy="86" r="4" fill="#EBEEF2"/>
  </g>
</svg>
)SVG";

const char* kArtflixCustomXml = R"XML(<theme>
	<formatVersion>4</formatVersion>
	<view name="system">
		<text name="info1" extra="true">
			<text>SplitForge automatically detects supported Windows PC games on the connected computer and launches 2 to 4 players in native split-screen with isolated controllers, saves, audio, and local or remote zero-VPN multiplayer.</text>
		</text>
		<text name="info1" extra="true" lang="PT">
			<text>O SplitForge detecta automaticamente os jogos de PC Windows instalados no computador conectado e abre de 2 a 4 jogadores em tela dividida nativa, com controles, saves, audio e multiplayer local ou remoto isolados.</text>
		</text>
		<text name="info2" extra="true">
			<text>SplitForge</text>
		</text>
		<text name="info3" extra="true">
			<text>2-4 Players Local + DirectNet</text>
		</text>
	</view>
</theme>
)XML";

const char* kArtflixThemeXml = R"XML(<theme>
    <formatVersion>4</formatVersion>
    <include>./../theme.xml</include>
    <include>./custom.xml</include>
</theme>
)XML";

}  // namespace

std::string RetroBatSync::xml_escape(const std::string& raw) {
    std::string out;
    out.reserve(raw.size() + 16);
    for (char c : raw) {
        switch (c) {
            case '&':  out += "&amp;";  break;
            case '<':  out += "&lt;";   break;
            case '>':  out += "&gt;";   break;
            case '"':  out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default:
                if (static_cast<unsigned char>(c) >= 0x20 || c == '\n' || c == '\r' || c == '\t') {
                    out.push_back(c);
                }
                break;
        }
    }
    return out;
}

std::string RetroBatSync::sanitize_rom_stem(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    bool prevSpace = false;
    for (unsigned char ch : name) {
        if (ch < 32 || ch == '<' || ch == '>' || ch == ':' || ch == '"' ||
            ch == '/' || ch == '\\' || ch == '|' || ch == '?' || ch == '*') {
            if (!prevSpace && !out.empty()) {
                out.push_back(' ');
                prevSpace = true;
            }
            continue;
        }
        if (ch == ' ') {
            if (!prevSpace && !out.empty()) {
                out.push_back(' ');
                prevSpace = true;
            }
        } else {
            out.push_back(static_cast<char>(ch));
            prevSpace = false;
        }
    }
    if (out.size() > 88) {
        out.resize(88);
        // Truncamento seguro para UTF-8: nunca corta no meio de uma sequência multibyte (acentos/CJK/TM)
        while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0u) == 0x80u) {
            out.pop_back();
        }
        if (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0u) == 0xC0u) {
            out.pop_back();
        }
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    if (out.empty()) out = "SplitForge Game";

    // Protege contra nomes de dispositivo DOS reservados do Windows (CON, PRN, AUX, NUL, COM1..9, LPT1..9)
    const std::string low = to_lower_ascii(out);
    if (low == "con" || low == "prn" || low == "aux" || low == "nul" ||
        ((low.rfind("com", 0) == 0 || low.rfind("lpt", 0) == 0) && low.size() == 4 &&
         low[3] >= '1' && low[3] <= '9')) {
        out += " Game";
    }
    return out;
}

bool RetroBatSync::is_valid_retrobat_root(const fs::path& rootDir) {
    if (rootDir.empty()) return false;
    std::error_code ec;
    if (!fs::is_directory(rootDir, ec)) return false;
    const bool hasEs     = fs::is_regular_file(rootDir / L"emulationstation" / L"emulationstation.exe", ec);
    const bool hasRb     = fs::is_regular_file(rootDir / L"RetroBat.exe", ec);
    const bool hasCfgDir = fs::is_directory(rootDir / L"emulationstation" / L".emulationstation", ec);
    return (hasEs && hasCfgDir) || (hasRb && hasCfgDir);
}

std::vector<fs::path> RetroBatSync::find_connected_retrobat_roots() {
    std::vector<fs::path> roots;
    const DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if ((mask & (1u << i)) == 0) continue;
        wchar_t drv[4] = {static_cast<wchar_t>(L'A' + i), L':', L'\\', L'\0'};
        const UINT dtype = GetDriveTypeW(drv);
        if (dtype != DRIVE_FIXED && dtype != DRIVE_REMOVABLE) continue;

        const fs::path root(drv);
        if (is_valid_retrobat_root(root)) {
            roots.push_back(root);
        } else if (is_valid_retrobat_root(root / L"RetroBat")) {
            roots.push_back(root / L"RetroBat");
        }
    }
    return roots;
}

bool RetroBatSync::load_entry_file(const fs::path& entryPath, RetroBatGameEntry& outEntry, std::string* outErr) {
    std::ifstream ifs(entryPath, std::ios::binary);
    if (!ifs) {
        if (outErr) *outErr = "Nao foi possivel abrir o arquivo .splitforge";
        return false;
    }
    try {
        nlohmann::json j = nlohmann::json::parse(ifs);
        outEntry = RetroBatGameEntry{};
        outEntry.schemaVersion  = j.value("schema_version", 1);
        outEntry.action         = j.value("action", "launch_game");
        outEntry.gameId         = j.value("game_id", "");
        outEntry.name           = j.value("name", wide_to_utf8(entryPath.stem().wstring()));
        outEntry.executablePath = utf8_to_wide(j.value("executable", ""));
        outEntry.installDir     = utf8_to_wide(j.value("install_dir", ""));
        outEntry.steamAppId     = j.value("steam_app_id", 0u);
        outEntry.engine         = j.value("engine", "generic");
        outEntry.arch           = j.value("arch", "x64");
        outEntry.networkMode    = j.value("network_mode", "");
        outEntry.hasPhoton      = j.value("has_photon", false);
        outEntry.hasEos         = j.value("has_eos", false);
        outEntry.hasGalaxy      = j.value("has_galaxy", false);
        outEntry.hasSteamStub   = j.value("has_steamstub", false);
        outEntry.pcName         = j.value("pc_name", "");

        std::error_code ec;
        fs::path parent = fs::weakly_canonical(entryPath.parent_path(), ec);
        if (parent.filename() == L"splitforge" && parent.parent_path().filename() == L"roms") {
            outEntry.retrobatRoot = parent.parent_path().parent_path();
        }
        return true;
    } catch (const std::exception& e) {
        if (outErr) *outErr = e.what();
        return false;
    }
}

bool RetroBatSync::notify_emulationstation_reload() {
    HINTERNET hSession = WinHttpOpen(L"SplitForge-RetroBat/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;
    WinHttpSetTimeouts(hSession, 250, 250, 250, 350);

    bool ok = false;
    HINTERNET hConn = WinHttpConnect(hSession, L"127.0.0.1", 1234, 0);
    if (hConn) {
        HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", L"/reloadgames", nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
        if (hReq) {
            if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(hReq, nullptr)) {
                DWORD code = 0, sz = sizeof(code);
                if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                        WINHTTP_HEADER_NAME_BY_INDEX, &code, &sz, WINHTTP_NO_HEADER_INDEX) &&
                    code >= 200 && code < 400) {
                    ok = true;
                }
            }
            WinHttpCloseHandle(hReq);
        }
        WinHttpCloseHandle(hConn);
    }
    WinHttpCloseHandle(hSession);
    return ok;
}

RetroBatSyncReport RetroBatSync::sync_drive(const fs::path& retrobatRoot,
                                            const AppSettings& settings,
                                            bool notifyEmulationStation,
                                            const fs::path& libraryCachePath) {
    GameLibrary lib;
    const auto games     = lib.scan_all_games(settings, libraryCachePath, /*forceRescan=*/false);
    const auto cacheDirs = discover_steam_cache_dirs();
    return sync_games_to_drive(retrobatRoot, games, cacheDirs, notifyEmulationStation);
}

RetroBatSyncReport RetroBatSync::sync_games_to_drive(const fs::path& retrobatRoot,
                                                     const std::vector<GameEntry>& games,
                                                     const std::vector<fs::path>& steamCacheDirs,
                                                     bool notifyEmulationStation) {
    ScopedComInit comGuard;
    IWICImagingFactory* wicFactory = create_wic_factory();

    RetroBatSyncReport rep{};
    rep.pcName       = get_current_pc_name();
    rep.romsDir      = retrobatRoot / L"roms" / L"splitforge";
    rep.gamelistPath = rep.romsDir / L"gamelist.xml";

    if (retrobatRoot.empty()) {
        if (wicFactory) wicFactory->Release();
        rep.error = "Caminho raiz do RetroBat vazio.";
        return rep;
    }

    std::error_code ec;
    const fs::path mediaImgDir  = rep.romsDir / L"media" / L"images";
    const fs::path mediaMarqDir = rep.romsDir / L"media" / L"marquees";
    const fs::path mediaThmDir  = rep.romsDir / L"media" / L"thumbs";
    fs::create_directories(mediaImgDir, ec);
    fs::create_directories(mediaMarqDir, ec);
    fs::create_directories(mediaThmDir, ec);
    if (ec) {
        if (wicFactory) wicFactory->Release();
        rep.error = "Falha ao criar pasta roms/splitforge: " + ec.message();
        return rep;
    }

    // Confere o art_ver anterior para que capas antigas esticadas de 460x215 sejam atualizadas sozinhas para cards 600x600 enquadrados + logos aparados!
    int prevArtVer = 0;
    {
        std::ifstream mIfs(rep.romsDir / L".last_pc_sync.json", std::ios::binary);
        if (mIfs) {
            try {
                nlohmann::json mj = nlohmann::json::parse(mIfs);
                prevArtVer = mj.value("art_ver", 0);
            } catch (...) {}
        }
    }
    const bool forceArtRegen = (prevArtVer < kRetroBatArtVer);

    const auto existingMeta = parse_existing_gamelist_meta(rep.gamelistPath);

    std::set<std::string> keepRomFilesLower;
    std::set<std::string> keepMediaFilesLower;
    std::set<std::string> usedStemsLower;

    struct XmlItem {
        std::string relPath;
        std::string name;
        std::string desc;
        std::string imageRel;
        std::string marqueeRel;
        std::string thumbRel;
        std::string players;
        std::string genre;
        std::string developer;
    };
    std::vector<XmlItem> xmlItems;
    std::ostringstream sigStream;
    sigStream << rep.pcName << "|v" << kRetroBatArtVer << "|";

    // 1. Jogos de 64 bits suportados instalados NESTE PC Windows conectado.
    // Em ordem fixa (nome, depois id): com nomes iguais, quem fica com "Nome.splitforge" e quem ganha o sufixo
    // " (id)" não depende da ordem da lista (antes os arquivos trocavam de jogo e o histórico ia junto)
    std::vector<const GameEntry*> ordered;
    ordered.reserve(games.size());
    for (const auto& g : games) ordered.push_back(&g);
    std::stable_sort(ordered.begin(), ordered.end(), [](const GameEntry* x, const GameEntry* y) {
        const std::string nx = to_lower_ascii(sanitize_rom_stem(x->name));
        const std::string ny = to_lower_ascii(sanitize_rom_stem(y->name));
        if (nx != ny) return nx < ny;
        return x->id < y->id;
    });
    for (const GameEntry* gp : ordered) {
        const GameEntry& g = *gp;
        if (g.arch != PeArch::X64) {
            ++rep.skipped32Bit;
            continue;
        }
        if (g.executablePath.empty() || !fs::is_regular_file(g.executablePath, ec)) continue;

        std::string stem = sanitize_rom_stem(g.name);
        std::string stemLow = to_lower_ascii(stem);
        if (!usedStemsLower.insert(stemLow).second) {
            stem += " (" + g.id + ")";
            stemLow = to_lower_ascii(stem);
            usedStemsLower.insert(stemLow);
        }

        const std::string fileName = stem + ".splitforge";
        const fs::path entryPath   = rep.romsDir / utf8_to_wide(fileName);
        keepRomFilesLower.insert(to_lower_ascii(fileName));

        const std::string netMode = build_network_summary(g);

        nlohmann::json j;
        j["schema_version"] = 1;
        j["action"]         = "launch_game";
        j["game_id"]        = g.id;
        j["name"]           = g.name;
        j["executable"]     = wide_to_utf8(g.executablePath.wstring());
        j["install_dir"]    = wide_to_utf8(g.installDir.wstring());
        j["steam_app_id"]   = g.steamAppId;
        j["engine"]         = g.engineHint.empty() ? "generic" : g.engineHint;
        j["arch"]           = pe_arch_name(g.arch);
        j["network_mode"]   = netMode;
        j["has_photon"]     = g.hasPhotonSdk;
        j["has_eos"]        = g.hasEosSdk;
        j["has_galaxy"]     = g.hasGalaxySdk;
        j["has_steamstub"]  = g.hasSteamStubDrm;
        j["pc_name"]        = rep.pcName;

        const std::string serialized = j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
        bool needWrite = true;
        if (fs::is_regular_file(entryPath, ec)) {
            std::ifstream prevIfs(entryPath, std::ios::binary);
            if (prevIfs) {
                std::ostringstream prevOss;
                prevOss << prevIfs.rdbuf();
                if (prevOss.str() == serialized) needWrite = false;
            }
        }
        if (needWrite) {
            if (!write_text_file_atomic(entryPath, serialized)) continue;
            rep.changed = true;
        }

        // Monta capa do jogo 600x600 bem enquadrada + logo marquee centralizado e com alfa aparado em roms/splitforge/media
        std::string imgRel, marqRel, thmRel;
        const std::string artSlug = (g.steamAppId != 0 && g.steamAppId != 480)
                                        ? ("app_" + std::to_string(g.steamAppId))
                                        : ("game_" + std::to_string(fnv1a_64(g.id)));
        const fs::path dstTileJpg    = mediaImgDir / utf8_to_wide(artSlug + ".jpg");
        const fs::path dstMarqueePng = mediaMarqDir / utf8_to_wide(artSlug + ".png");
        const fs::path dstThumbJpg   = mediaThmDir / utf8_to_wide(artSlug + ".jpg");

        if (g.steamAppId != 0 && g.steamAppId != 480) {
            const GameArtPaths art = find_steam_art(g.steamAppId, steamCacheDirs, true);
            bool hasTile = false, hasMarq = false, hasThumb = false;
            build_steam_game_retrobat_art(
                wicFactory, art, dstTileJpg, dstMarqueePng, dstThumbJpg, forceArtRegen,
                hasTile, hasMarq, hasThumb);

            // Cópia bruta como alternativa se houver imagem sintética/simulada que o WIC não decodifica (ex.: testes unitários)
            if (!hasTile) {
                const fs::path rawSrc = !art.capsulePath.empty() ? art.capsulePath
                                                                 : (!art.headerPath.empty() ? art.headerPath : art.heroPath);
                if (copy_file_if_changed(rawSrc, dstTileJpg)) hasTile = true;
            }
            if (!hasMarq && !art.logoPath.empty()) {
                if (copy_file_if_changed(art.logoPath, dstMarqueePng)) hasMarq = true;
            }
            if (!hasThumb && hasTile) {
                if (copy_file_if_changed(dstTileJpg, dstThumbJpg)) hasThumb = true;
            }

            if (hasTile) {
                imgRel = "./media/images/" + artSlug + ".jpg";
                keepMediaFilesLower.insert(to_lower_ascii(wide_to_utf8(dstTileJpg.wstring())));
                ++rep.artCopied;
            }
            if (hasMarq) {
                marqRel = "./media/marquees/" + artSlug + ".png";
                keepMediaFilesLower.insert(to_lower_ascii(wide_to_utf8(dstMarqueePng.wstring())));
                ++rep.artCopied;
            }
            if (hasThumb) {
                thmRel = "./media/thumbs/" + artSlug + ".jpg";
                keepMediaFilesLower.insert(to_lower_ascii(wide_to_utf8(dstThumbJpg.wstring())));
            }
        }

        // Para jogos externos sem arte da Steam (ex.: Card Wars), renderiza um card limpo 600x600 com tipografia + ícone do exe!
        if (imgRel.empty()) {
            const bool needCard = forceArtRegen || !fs::is_regular_file(dstTileJpg, ec);
            bool cardOk = !needCard;
            if (needCard) {
                const fs::path iconExe = find_preferred_icon_exe(g.installDir, g.executablePath);
                cardOk = render_clean_text_card_jpg(
                    wicFactory, g.name, "SPLIT-SCREEN  •  2-6 JOGADORES", iconExe, dstTileJpg);
            }
            if (cardOk && fs::is_regular_file(dstTileJpg, ec)) {
                imgRel = "./media/images/" + artSlug + ".jpg";
                keepMediaFilesLower.insert(to_lower_ascii(wide_to_utf8(dstTileJpg.wstring())));
                if (copy_file_if_changed(dstTileJpg, dstThumbJpg)) {
                    thmRel = "./media/thumbs/" + artSlug + ".jpg";
                    keepMediaFilesLower.insert(to_lower_ascii(wide_to_utf8(dstThumbJpg.wstring())));
                }
                ++rep.artCopied;
            }
        }

        XmlItem xi;
        xi.relPath    = "./" + fileName;
        xi.name       = g.name;
        xi.desc       = "Split-Screen 2-6 jogadores por monitor via SplitForge | Engine: " + pretty_engine_name(g.engineHint) +
                        " | Rede: " + netMode + " | PC conectado: " + rep.pcName +
                        ". Aperte A para escolher jogadores, layout e proporcao com o controle.";
        xi.imageRel   = imgRel;
        xi.marqueeRel = marqRel;
        xi.thumbRel   = thmRel;
        xi.players    = "2-6";
        xi.genre      = "PC Split-Screen Co-op";
        xi.developer  = "SplitForge (" + pretty_engine_name(g.engineHint) + ")";
        xmlItems.push_back(std::move(xi));

        sigStream << g.id << ":" << wide_to_utf8(g.executablePath.wstring()) << ";";
        ++rep.gamesSynced;
    }

    // 2. Ações utilitárias do console SplitForge sempre disponíveis (cards limpos só com tipografia — SEM ícone quadrado do app esticado!)
    auto add_utility_entry = [&](const std::string& fileName,
                                 const std::string& action,
                                 const std::string& displayName,
                                 const std::string& cardTitle,
                                 const std::string& cardSub,
                                 const std::string& cardSlug,
                                 const std::string& desc) {
        keepRomFilesLower.insert(to_lower_ascii(fileName));
        nlohmann::json uj;
        uj["schema_version"] = 1;
        uj["action"]         = action;
        uj["name"]           = displayName;
        uj["pc_name"]        = rep.pcName;
        const std::string serialized = uj.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
        const fs::path p = rep.romsDir / utf8_to_wide(fileName);
        bool needWrite = true;
        if (fs::is_regular_file(p, ec)) {
            std::ifstream ifs(p, std::ios::binary);
            std::ostringstream oss;
            oss << ifs.rdbuf();
            if (oss.str() == serialized) needWrite = false;
        }
        if (needWrite) {
            write_text_file_atomic(p, serialized);
        }

        const fs::path dstCard = mediaImgDir / utf8_to_wide(cardSlug + ".jpg");
        std::string cardRel;
        if (forceArtRegen || !fs::is_regular_file(dstCard, ec)) {
            render_clean_text_card_jpg(wicFactory, cardTitle, cardSub, {}, dstCard);
        }
        if (fs::is_regular_file(dstCard, ec)) {
            cardRel = "./media/images/" + cardSlug + ".jpg";
            keepMediaFilesLower.insert(to_lower_ascii(wide_to_utf8(dstCard.wstring())));
        }

        XmlItem ui;
        ui.relPath   = "./" + fileName;
        ui.name      = displayName;
        ui.desc      = desc;
        ui.imageRel  = cardRel;
        ui.thumbRel  = cardRel;
        ui.players   = "1-4";
        ui.genre     = "Utilitario SplitForge";
        ui.developer = "SplitForge";
        xmlItems.push_back(std::move(ui));
    };

    add_utility_entry(
        "_Atualizar Jogos deste PC.splitforge",
        "sync",
        "[Atualizar Jogos deste PC]",
        "ATUALIZAR JOGOS",
        "ESCANEAR ESTE PC WINDOWS",
        "_util_sync_pc",
        "Escaneia o computador Windows conectado agora (" + rep.pcName +
            ") e atualiza a lista de jogos suportados pelo SplitForge no RetroBat.");
    add_utility_entry(
        "_Abrir SplitForge Completo.splitforge",
        "open_gui",
        "[Abrir Painel Completo SplitForge]",
        "SPLITFORGE",
        "ABRIR PAINEL COMPLETO",
        "_util_open_gui",
        "Abre a interface completa do SplitForge para configurar DirectNet (amigos remotos sem VPN), pastas extras e hooks avancados.");

    // 3. Remove entradas .splitforge obsoletas de PCs anteriores ou de jogos desinstalados
    for (const auto& entry : fs::directory_iterator(rep.romsDir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string ext = to_lower_ascii(wide_to_utf8(entry.path().extension().wstring()));
        if (ext != ".splitforge") continue;
        const std::string fnameLow = to_lower_ascii(wide_to_utf8(entry.path().filename().wstring()));
        if (keepRomFilesLower.find(fnameLow) == keepRomFilesLower.end()) {
            fs::remove(entry.path(), ec);
            if (!ec) {
                ++rep.staleRemoved;
                rep.changed = true;
            }
        }
    }

    // Remove arquivos de mídia órfãos de jogos de PC removidos ou de formatos de arte antigos
    for (const fs::path& mdir : {mediaImgDir, mediaMarqDir, mediaThmDir}) {
        for (const auto& entry : fs::directory_iterator(mdir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            const std::string key = to_lower_ascii(wide_to_utf8(entry.path().wstring()));
            if (keepMediaFilesLower.find(key) == keepMediaFilesLower.end()) {
                fs::remove(entry.path(), ec);
            }
        }
    }

    // 4. Grava gamelist.xml limpo em UTF-8 (preservando histórico de jogo e favoritos existentes)
    std::ostringstream xml;
    xml << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    xml << "<gameList>\n";
    for (const auto& item : xmlItems) {
        xml << "\t<game>\n";
        xml << "\t\t<path>" << xml_escape(item.relPath) << "</path>\n";
        xml << "\t\t<name>" << xml_escape(item.name) << "</name>\n";
        xml << "\t\t<desc>" << xml_escape(item.desc) << "</desc>\n";
        if (!item.imageRel.empty())   xml << "\t\t<image>" << xml_escape(item.imageRel) << "</image>\n";
        if (!item.marqueeRel.empty()) xml << "\t\t<marquee>" << xml_escape(item.marqueeRel) << "</marquee>\n";
        if (!item.thumbRel.empty())   xml << "\t\t<thumbnail>" << xml_escape(item.thumbRel) << "</thumbnail>\n";
        if (!item.players.empty())    xml << "\t\t<players>" << xml_escape(item.players) << "</players>\n";
        if (!item.genre.empty())      xml << "\t\t<genre>" << xml_escape(item.genre) << "</genre>\n";
        if (!item.developer.empty())  xml << "\t\t<developer>" << xml_escape(item.developer) << "</developer>\n";

        if (auto it = existingMeta.find(to_lower_ascii(item.relPath)); it != existingMeta.end()) {
            const auto& m = it->second;
            if (!m.playcount.empty())  xml << "\t\t<playcount>" << m.playcount << "</playcount>\n";
            if (!m.lastplayed.empty()) xml << "\t\t<lastplayed>" << m.lastplayed << "</lastplayed>\n";
            if (!m.gametime.empty())   xml << "\t\t<gametime>" << m.gametime << "</gametime>\n";
            if (!m.favorite.empty())   xml << "\t\t<favorite>" << m.favorite << "</favorite>\n";
            if (!m.rating.empty())     xml << "\t\t<rating>" << m.rating << "</rating>\n";
        }
        xml << "\t</game>\n";
    }
    xml << "</gameList>\n";

    const std::string xmlStr = xml.str();
    bool gamelistDiff = true;
    if (fs::is_regular_file(rep.gamelistPath, ec)) {
        std::ifstream ifs(rep.gamelistPath, std::ios::binary);
        std::ostringstream oss;
        oss << ifs.rdbuf();
        if (oss.str() == xmlStr) gamelistDiff = false;
    }
    if (gamelistDiff) {
        if (!write_text_file_atomic(rep.gamelistPath, xmlStr)) {
            if (wicFactory) wicFactory->Release();
            rep.error = "Falha ao gravar gamelist.xml do SplitForge no RetroBat.";
            return rep;
        }
        rep.changed = true;
    }

    // 5. Persiste o marcador compacto de sincronização do PC (.last_pc_sync.json)
    const uint64_t sigHash = fnv1a_64(sigStream.str());
    nlohmann::json marker;
    marker["pc_name"]      = rep.pcName;
    marker["art_ver"]      = kRetroBatArtVer;
    marker["games_synced"] = rep.gamesSynced;
    marker["sig_hash"]     = sigHash;
    write_text_file_atomic(rep.romsDir / L".last_pc_sync.json", marker.dump(2, ' ', false, nlohmann::json::error_handler_t::replace));

    if (notifyEmulationStation && rep.changed) {
        rep.esNotified = notify_emulationstation_reload();
    }

    if (wicFactory) wicFactory->Release();
    rep.ok = true;
    Logger::instance().info(
        "RetroBat",
        "Synced " + std::to_string(rep.gamesSynced) + " supported PC games to " +
            wide_to_utf8(rep.romsDir.wstring()) + " (removed stale=" + std::to_string(rep.staleRemoved) +
            ", art=" + std::to_string(rep.artCopied) + ", changed=" + (rep.changed ? "true" : "false") + ").");
    return rep;
}

RetroBatInstallReport RetroBatSync::install_integration(const fs::path& retrobatRoot,
                                                        const fs::path& splitForgeBinDir,
                                                        const AppSettings& settings,
                                                        bool notifyEmulationStation) {
    RetroBatInstallReport rep{};
    rep.retrobatRoot = retrobatRoot;

    std::error_code ec;
    const fs::path esCfgRoot = retrobatRoot / L"emulationstation" / L".emulationstation";
    if (!fs::is_directory(esCfgRoot, ec)) {
        rep.error = "Pasta emulationstation\\.emulationstation nao encontrada em " + wide_to_utf8(retrobatRoot.wstring());
        return rep;
    }

    // 1. Implanta os binários portáteis e o runtime do SplitForge em <retrobatRoot>/emulators/splitforge
    const fs::path dstEmuDir = retrobatRoot / L"emulators" / L"splitforge";
    fs::create_directories(dstEmuDir, ec);
    const bool exeOk  = copy_file_if_changed(splitForgeBinDir / L"SplitForge.exe",        dstEmuDir / L"SplitForge.exe");
    const bool hookOk = copy_file_if_changed(splitForgeBinDir / L"splitforge_hook64.dll", dstEmuDir / L"splitforge_hook64.dll");
    copy_directory_tree_overwrite(splitForgeBinDir / L"assets",   dstEmuDir / L"assets");
    copy_directory_tree_overwrite(splitForgeBinDir / L"profiles", dstEmuDir / L"profiles");
    copy_directory_tree_overwrite(splitForgeBinDir / L"runtime",  dstEmuDir / L"runtime");
    rep.copiedRuntime = exeOk && hookOk;

    // 2. Grava o es_systems_splitforge.cfg avulso (NUNCA modifica o es_systems.cfg base do RetroBat!)
    const std::string sysXml =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!-- SplitForge Native Split-Screen Console Integration for RetroBat -->\n"
        "<systemList>\n"
        "  <system>\n"
        "    <name>splitforge</name>\n"
        "    <fullname>SplitForge</fullname>\n"
        "    <manufacturer>PC Windows</manufacturer>\n"
        "    <release>2026</release>\n"
        "    <hardware>console</hardware>\n"
        "    <path>~\\..\\roms\\splitforge</path>\n"
        "    <extension>.splitforge</extension>\n"
        "    <command>\"%HOME%\\..\\emulators\\splitforge\\SplitForge.exe\" --retrobat-launch %ROM% --mode %CORE%</command>\n"
        "    <emulators>\n"
        "      <emulator name=\"splitforge\">\n"
        "        <cores>\n"
        "          <core default=\"true\">quick</core>\n"
        "          <core>2p_auto</core>\n"
        "          <core>3p_auto</core>\n"
        "          <core>4p_auto</core>\n"
        "          <core>5p_auto</core>\n"
        "          <core>6p_auto</core>\n"
        "          <core>gui</core>\n"
        "        </cores>\n"
        "      </emulator>\n"
        "    </emulators>\n"
        "    <platform>pc</platform>\n"
        "    <theme>splitforge</theme>\n"
        "  </system>\n"
        "</systemList>\n";
    rep.wroteSystemCfg = write_text_file_atomic(esCfgRoot / L"es_systems_splitforge.cfg", sysXml);

    // 3. Grava hooks de sincronização automática independentes da letra do drive para o início do EmulationStation e o update-gamelists
    const std::string syncBat =
        "@echo off\r\n"
        "set \"RB_ROOT=%~dp0..\\..\\..\\..\"\r\n"
        "if exist \"%RB_ROOT%\\emulators\\splitforge\\SplitForge.exe\" (\r\n"
        "    \"%RB_ROOT%\\emulators\\splitforge\\SplitForge.exe\" --retrobat-sync \"%RB_ROOT%\" --notify-es\r\n"
        ")\r\n";
    const bool s1 = write_text_file_atomic(esCfgRoot / L"scripts" / L"start" / L"sync_splitforge.bat", syncBat);
    const bool s2 = write_text_file_atomic(esCfgRoot / L"scripts" / L"update-gamelists" / L"sync_splitforge.bat", syncBat);
    rep.wroteStartupScripts = s1 && s2;

    // Logotipo do console só em tipografia ("SPLITFORGE" — SEM ícone quadrado do app!)
    const fs::path wordmarkPng = dstEmuDir / L"assets" / L"splitforge_wordmark.png";
    const fs::path sfBg        = dstEmuDir / L"assets" / L"splitforge_bg.jpg";

    // 4. Instala o logotipo e a arte do console nativo SplitForge no es-theme-carbon (se existir)
    const fs::path carbonDir = esCfgRoot / L"themes" / L"es-theme-carbon";
    if (fs::is_directory(carbonDir, ec)) {
        // Remove o SVG antigo com tags <text> (o NanoSVG descarta <text>!) para o ES carregar o logotipo nítido em PNG!
        fs::remove(carbonDir / L"art" / L"logos" / L"splitforge.svg", ec);

        bool lOk = false;
        if (fs::is_regular_file(wordmarkPng, ec)) {
            lOk = copy_file_if_changed(wordmarkPng, carbonDir / L"art" / L"logos" / L"splitforge.png");
            copy_file_if_changed(wordmarkPng, carbonDir / L"art" / L"consoles" / L"splitforge.png");
        }
        const bool cOk = write_text_file_atomic(carbonDir / L"art" / L"controllers" / L"splitforge.svg", kSplitForgeControllerSvg);

        const fs::path dstBg = carbonDir / L"art" / L"background" / L"splitforge.jpg";
        if (fs::is_regular_file(sfBg, ec)) {
            copy_file_if_changed(sfBg, dstBg);
        } else if (!fs::is_regular_file(dstBg, ec)) {
            const fs::path winBg = carbonDir / L"art" / L"background" / L"windows.jpg";
            if (fs::is_regular_file(winBg, ec)) copy_file_if_changed(winBg, dstBg);
        }
        rep.installedCarbonArt = lOk && cOk;
    }

    // 5. Instala o logotipo do console nativo SplitForge e a pasta de tema no Alekfull-ARTFLIX (se existir)
    const fs::path artflixDir = esCfgRoot / L"themes" / L"Alekfull-ARTFLIX";
    if (fs::is_directory(artflixDir, ec)) {
        const fs::path sfThemeDir = artflixDir / L"splitforge";
        const bool t1 = write_text_file_atomic(sfThemeDir / L"theme.xml", kArtflixThemeXml);
        const bool t2 = write_text_file_atomic(sfThemeDir / L"custom.xml", kArtflixCustomXml);
        if (fs::is_regular_file(wordmarkPng, ec)) {
            copy_file_if_changed(wordmarkPng, artflixDir / L"assets" / L"logos" / L"splitforge.png");
            copy_file_if_changed(wordmarkPng, artflixDir / L"assets" / L"coinops" / L"splitforge.png");
        }
        const fs::path winArt = artflixDir / L"assets" / L"arts" / L"windows.jpg";
        const fs::path bgSrc  = fs::is_regular_file(sfBg, ec) ? sfBg : winArt;
        if (fs::is_regular_file(bgSrc, ec)) {
            copy_file_if_changed(bgSrc, artflixDir / L"assets" / L"arts" / L"splitforge.jpg");
            copy_file_if_changed(bgSrc, artflixDir / L"assets" / L"arts" / L"720" / L"splitforge.jpg");
            copy_file_if_changed(bgSrc, artflixDir / L"assets" / L"arts" / L"540" / L"splitforge.jpg");
        }
        rep.installedArtflixArt = t1 && t2;
    }

    // 6. Varre na hora o PC Windows conectado e preenche roms/splitforge
    rep.syncReport = sync_drive(retrobatRoot, settings, notifyEmulationStation);
    rep.ok = rep.wroteSystemCfg && rep.wroteStartupScripts && rep.syncReport.ok;
    if (!rep.ok && rep.error.empty()) {
        rep.error = rep.syncReport.error.empty() ? "Falha parcial ao instalar integracao do RetroBat." : rep.syncReport.error;
    }
    return rep;
}

}  // namespace sf
