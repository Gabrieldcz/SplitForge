#pragma once

// Utilitários internos compartilhados pelos arquivos de implementação da interface (app_ui.cpp, app_tasks.cpp e view_*.cpp).
// Não faz parte da interface pública do SplitForgeApp: só os .cpp da pasta ui/ incluem este header.

#include "ui/app_ui.hpp"
#include "ui/ui_logic.hpp"

#include "core/diagnostics/logger.hpp"
#include "core/patcher/backup_journal.hpp"
#include "core/steam_emu/steam_emu_manager.hpp"
#include "shared/utf8_util.hpp"

#include <commdlg.h>
#include <imgui.h>
#include <shellapi.h>
#include <shlobj.h>
#include <xinput.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace sf {

namespace fs = std::filesystem;

namespace ui_detail {

inline fs::path get_exe_dir() {
    wchar_t buf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
    return fs::path(buf).parent_path();
}

inline std::string join_args(const std::vector<std::string>& args) {
    std::string out;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) out += " ";
        out += args[i];
    }
    return out;
}

inline std::vector<std::string> split_args(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    bool inQuotes = false;
    for (char c : line) {
        if (c == '"') {
            inQuotes = !inQuotes;
        } else if (!inQuotes && (c == ' ' || c == '\t')) {
            if (!cur.empty()) {
                out.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

inline void copy_to_buf(char* dst, size_t dstSize, const std::string& src) {
    if (!dst || dstSize == 0) return;
    const size_t n = std::min(src.size(), dstSize - 1);
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

inline std::string format_hotkey_label(uint32_t mod, uint32_t vk) {
    std::string s;
    if (mod & MOD_CONTROL) s += "Ctrl+";
    if (mod & MOD_ALT)     s += "Alt+";
    if (mod & MOD_SHIFT)   s += "Shift+";
    if (vk >= 'A' && vk <= 'Z') s.push_back(static_cast<char>(vk));
    else if (vk >= VK_F1 && vk <= VK_F12) s += "F" + std::to_string(vk - VK_F1 + 1);
    else s += "VK_" + std::to_string(vk);
    return s;
}

// 12 cores de identidade de jogador distintas e de alto contraste (até 6 jogadores por monitor, 12 com vários monitores)
inline constexpr int kPlayerPaletteSize = 12;

inline const ImVec4 kPlayerAccentVec[kPlayerPaletteSize] = {
    ImVec4(0.894f, 0.482f, 0.180f, 1.0f),  // P1  Cobre        #E47B2E
    ImVec4(0.290f, 0.565f, 0.851f, 1.0f),  // P2  Azul-céu     #4A90D9
    ImVec4(0.247f, 0.659f, 0.463f, 1.0f),  // P3  Esmeralda    #3FA876
    ImVec4(0.620f, 0.435f, 0.839f, 1.0f),  // P4  Violeta      #9E6FD6
    ImVec4(0.902f, 0.714f, 0.231f, 1.0f),  // P5  Dourado      #E6B63B
    ImVec4(0.878f, 0.353f, 0.478f, 1.0f),  // P6  Coral        #E05A7A
    ImVec4(0.200f, 0.710f, 0.784f, 1.0f),  // P7  Ciano        #33B5C8
    ImVec4(0.510f, 0.769f, 0.235f, 1.0f),  // P8  Lima         #82C43C
    ImVec4(0.941f, 0.541f, 0.294f, 1.0f),  // P9  Âmbar        #F08A4B
    ImVec4(0.420f, 0.486f, 0.902f, 1.0f),  // P10 Índigo       #6B7CE6
    ImVec4(0.235f, 0.769f, 0.655f, 1.0f),  // P11 Verde-água   #3CC4A7
    ImVec4(0.788f, 0.392f, 0.722f, 1.0f),  // P12 Orquídea     #C964B8
};

inline const ImU32 kPlayerFillU32[kPlayerPaletteSize] = {
    IM_COL32(228, 123, 46, 56),
    IM_COL32(74, 144, 217, 56),
    IM_COL32(63, 168, 118, 56),
    IM_COL32(158, 111, 214, 56),
    IM_COL32(230, 182, 59, 56),
    IM_COL32(224, 90, 122, 56),
    IM_COL32(51, 181, 200, 56),
    IM_COL32(130, 196, 60, 56),
    IM_COL32(240, 138, 75, 56),
    IM_COL32(107, 124, 230, 56),
    IM_COL32(60, 196, 167, 56),
    IM_COL32(201, 100, 184, 56),
};

inline const ImU32 kPlayerBorderU32[kPlayerPaletteSize] = {
    IM_COL32(228, 123, 46, 235),
    IM_COL32(74, 144, 217, 235),
    IM_COL32(63, 168, 118, 235),
    IM_COL32(158, 111, 214, 235),
    IM_COL32(230, 182, 59, 235),
    IM_COL32(224, 90, 122, 235),
    IM_COL32(51, 181, 200, 235),
    IM_COL32(130, 196, 60, 235),
    IM_COL32(240, 138, 75, 235),
    IM_COL32(107, 124, 230, 235),
    IM_COL32(60, 196, 167, 235),
    IM_COL32(201, 100, 184, 235),
};

// Desenha uma textura com recorte que preserva a proporção, como o background-size: cover do CSS (zero esticamento!)
inline void draw_image_cover(ImDrawList* dl, const LoadedTexture& tex, ImVec2 p0, ImVec2 p1, ImU32 tint = IM_COL32(255, 255, 255, 255)) {
    if (!tex.valid()) return;
    const float boxW = p1.x - p0.x;
    const float boxH = p1.y - p0.y;
    if (boxW <= 1.0f || boxH <= 1.0f) return;

    const float boxAspect = boxW / boxH;
    const float texAspect = static_cast<float>(tex.width) / static_cast<float>(tex.height);

    ImVec2 uv0(0.0f, 0.0f), uv1(1.0f, 1.0f);
    if (texAspect > boxAspect) {
        const float keep = boxAspect / texAspect;
        const float crop = (1.0f - keep) * 0.5f;
        uv0.x = crop;
        uv1.x = 1.0f - crop;
    } else {
        const float keep = texAspect / boxAspect;
        // Puxa o recorte vertical um pouco para o centro-superior, onde ficam os personagens da arte hero
        const float crop = (1.0f - keep) * 0.35f;
        uv0.y = crop;
        uv1.y = crop + keep;
    }
    dl->AddImage(tex.id(), p0, p1, uv0, uv1, tint);
}

inline void draw_monitor_layout_icon(ImDrawList* dl, ImVec2 p0, ImVec2 p1, MonitorSplitLayout layout, int countOnMonitor,
                              bool isCustom, ImU32 lineCol, ImU32 fillCol) {
    const float w = p1.x - p0.x;
    const float h = p1.y - p0.y;
    const float g = 2.0f;
    auto cell = [&](float rx, float ry, float rw, float rh) {
        ImVec2 a(p0.x + rx * w + g * 0.5f, p0.y + ry * h + g * 0.5f);
        ImVec2 b(p0.x + (rx + rw) * w - g * 0.5f, p0.y + (ry + rh) * h - g * 0.5f);
        dl->AddRectFilled(a, b, fillCol, 2.0f);
        dl->AddRect(a, b, lineCol, 2.0f, 0, 1.1f);
    };
    if (isCustom) {
        cell(0.04f, 0.06f, 0.56f, 0.62f);
        cell(0.42f, 0.30f, 0.54f, 0.62f);
        return;
    }
    const int n = std::clamp(countOnMonitor, 1, kMaxPlayersPerMonitor);
    const SharedRect unit{0, 0, 1000, 1000};
    const auto rects = compute_single_monitor_rects(unit, n, layout, 0, AspectFitMode::FillSlot);
    for (const auto& r : rects) {
        cell(static_cast<float>(r.x) / 1000.0f, static_cast<float>(r.y) / 1000.0f,
             static_cast<float>(r.width) / 1000.0f, static_cast<float>(r.height) / 1000.0f);
    }
}

}  // namespace ui_detail

}  // namespace sf
