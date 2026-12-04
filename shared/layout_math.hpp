#pragma once

#include "ipc_protocol.hpp"

#include <algorithm>
#include <numeric>
#include <string>
#include <vector>

namespace sf {

enum class LayoutPreset : int {
    TwoHorizontal         = 0,  // Lado a lado (E / D)
    TwoVertical           = 1,  // Em cima / embaixo
    ThreeTopWide          = 2,  // Larga em cima, 2 divididas embaixo
    ThreeLeftWide         = 3,  // Alta à esquerda, 2 empilhadas à direita
    FourGrid              = 4,  // Grade 2x2
    MultiMonitor          = 5,  // Distribuição flexível por jogador entre vários monitores
    Custom                = 6,  // Retângulos definidos pelo usuário
    FiveTopTwoBottomThree = 7,  // 5P: 2 em cima + 3 embaixo
    SixGrid3x2            = 8,  // 6P: 3 colunas x 2 linhas
    SixGrid2x3            = 9,  // 6P: 2 colunas x 3 linhas
};

// Layout de divisão por monitor usado para 1..6 jogadores atribuídos a um único monitor físico.
enum class MonitorSplitLayout : int {
    Auto                  = 0,   // Melhor padrão para a quantidade de jogadores atribuída ao monitor (1..6)
    Horizontal            = 1,   // N colunas verticais lado a lado (2P, 3P, 4P)
    Vertical              = 2,   // N linhas horizontais empilhadas (2P, 3P)
    ThreeTopWide          = 3,   // 3P: 1 larga em cima + 2 embaixo
    ThreeLeftWide         = 4,   // 3P: 1 alta à esquerda + 2 empilhadas à direita
    FourGrid              = 5,   // 4P: grade 2x2
    FourTopOneBottomThree = 6,   // 4P: 1 larga em cima + 3 embaixo
    FiveTopTwoBottomThree = 7,   // 5P: 2 em cima + 3 embaixo
    FiveTopThreeBottomTwo = 8,   // 5P: 3 em cima + 2 embaixo
    FiveLeftOneRightGrid  = 9,   // 5P: 1 alta à esquerda + grade 2x2 à direita
    SixGrid3x2            = 10,  // 6P: 3 colunas x 2 linhas
    SixGrid2x3            = 11,  // 6P: 2 colunas x 3 linhas
};

inline const char* layout_preset_name(LayoutPreset p) {
    switch (p) {
        case LayoutPreset::TwoHorizontal:         return "2P Side-by-Side (H)";
        case LayoutPreset::TwoVertical:           return "2P Top / Bottom (V)";
        case LayoutPreset::ThreeTopWide:          return "3P Top Wide + 2 Bottom";
        case LayoutPreset::ThreeLeftWide:         return "3P Left Tall + 2 Right";
        case LayoutPreset::FourGrid:              return "4P Grid (2x2)";
        case LayoutPreset::MultiMonitor:          return "Multi-Monitor";
        case LayoutPreset::Custom:                return "Custom";
        case LayoutPreset::FiveTopTwoBottomThree: return "5P (2 Top + 3 Bottom)";
        case LayoutPreset::SixGrid3x2:            return "6P Grid (3x2)";
        case LayoutPreset::SixGrid2x3:            return "6P Grid (2x3)";
    }
    return "Unknown";
}

inline MonitorSplitLayout default_monitor_layout_for_count(int countOnMonitor) {
    switch (countOnMonitor) {
        case 1:  return MonitorSplitLayout::Auto;
        case 2:  return MonitorSplitLayout::Horizontal;
        case 3:  return MonitorSplitLayout::ThreeTopWide;
        case 4:  return MonitorSplitLayout::FourGrid;
        case 5:  return MonitorSplitLayout::FiveTopTwoBottomThree;
        case 6:  return MonitorSplitLayout::SixGrid3x2;
        default: return (countOnMonitor <= 1) ? MonitorSplitLayout::Auto : MonitorSplitLayout::SixGrid3x2;
    }
}

inline std::vector<MonitorSplitLayout> valid_monitor_layouts_for_count(int countOnMonitor) {
    switch (countOnMonitor) {
        case 0:
        case 1:
            return {MonitorSplitLayout::Auto};
        case 2:
            return {MonitorSplitLayout::Horizontal, MonitorSplitLayout::Vertical};
        case 3:
            return {MonitorSplitLayout::ThreeTopWide, MonitorSplitLayout::ThreeLeftWide,
                    MonitorSplitLayout::Horizontal, MonitorSplitLayout::Vertical};
        case 4:
            return {MonitorSplitLayout::FourGrid, MonitorSplitLayout::FourTopOneBottomThree,
                    MonitorSplitLayout::Horizontal};
        case 5:
            return {MonitorSplitLayout::FiveTopTwoBottomThree, MonitorSplitLayout::FiveTopThreeBottomTwo,
                    MonitorSplitLayout::FiveLeftOneRightGrid};
        case 6:
        default:
            return {MonitorSplitLayout::SixGrid3x2, MonitorSplitLayout::SixGrid2x3};
    }
}

inline MonitorSplitLayout resolve_effective_monitor_layout(MonitorSplitLayout requested, int countOnMonitor) {
    if (countOnMonitor <= 1) return MonitorSplitLayout::Auto;
    const auto valid = valid_monitor_layouts_for_count(countOnMonitor);
    if (requested == MonitorSplitLayout::Auto) {
        return default_monitor_layout_for_count(countOnMonitor);
    }
    if (std::find(valid.begin(), valid.end(), requested) != valid.end()) {
        return requested;
    }
    return default_monitor_layout_for_count(countOnMonitor);
}

inline const char* monitor_split_layout_name(MonitorSplitLayout lay, int countOnMonitor = 0) {
    const MonitorSplitLayout eff = (countOnMonitor > 0) ? resolve_effective_monitor_layout(lay, countOnMonitor) : lay;
    if (countOnMonitor == 1) return "Tela Cheia (1P)";
    switch (eff) {
        case MonitorSplitLayout::Auto:                  return "Automatico";
        case MonitorSplitLayout::Horizontal:
            if (countOnMonitor == 3) return "3 Colunas (Lado a Lado)";
            if (countOnMonitor == 4) return "4 Colunas (Ultrawide)";
            return "Lado a Lado";
        case MonitorSplitLayout::Vertical:
            if (countOnMonitor == 3) return "3 Linhas Empilhadas";
            return "Cima e Baixo";
        case MonitorSplitLayout::ThreeTopWide:          return "1 Cima + 2 Baixo";
        case MonitorSplitLayout::ThreeLeftWide:         return "1 Esq + 2 Dir";
        case MonitorSplitLayout::FourGrid:              return "Grade 2x2";
        case MonitorSplitLayout::FourTopOneBottomThree: return "1 Cima + 3 Baixo";
        case MonitorSplitLayout::FiveTopTwoBottomThree: return "2 Cima + 3 Baixo";
        case MonitorSplitLayout::FiveTopThreeBottomTwo: return "3 Cima + 2 Baixo";
        case MonitorSplitLayout::FiveLeftOneRightGrid:  return "1 Esq + Grade 2x2";
        case MonitorSplitLayout::SixGrid3x2:            return "Grade 3x2 (3 Col x 2 Lin)";
        case MonitorSplitLayout::SixGrid2x3:            return "Grade 2x3 (2 Col x 3 Lin)";
    }
    return "Automatico";
}

inline const char* monitor_split_layout_short_name(MonitorSplitLayout lay, int countOnMonitor = 0) {
    const MonitorSplitLayout eff = (countOnMonitor > 0) ? resolve_effective_monitor_layout(lay, countOnMonitor) : lay;
    if (countOnMonitor == 1) return "Cheia";
    switch (eff) {
        case MonitorSplitLayout::Auto:                  return "Auto";
        case MonitorSplitLayout::Horizontal:            return (countOnMonitor >= 3) ? "Colunas" : "Lado";
        case MonitorSplitLayout::Vertical:              return (countOnMonitor >= 3) ? "Linhas" : "Cima/Baixo";
        case MonitorSplitLayout::ThreeTopWide:          return "1+2 Topo";
        case MonitorSplitLayout::ThreeLeftWide:         return "1+2 Lat.";
        case MonitorSplitLayout::FourGrid:              return "Grade 2x2";
        case MonitorSplitLayout::FourTopOneBottomThree: return "1+3 Topo";
        case MonitorSplitLayout::FiveTopTwoBottomThree: return "2+3";
        case MonitorSplitLayout::FiveTopThreeBottomTwo: return "3+2";
        case MonitorSplitLayout::FiveLeftOneRightGrid:  return "1+Grade";
        case MonitorSplitLayout::SixGrid3x2:            return "Grade 3x2";
        case MonitorSplitLayout::SixGrid2x3:            return "Grade 2x3";
    }
    return "Auto";
}

struct MonitorInfo {
    int          index = 0;
    std::wstring deviceName;
    std::string  friendlyName;
    SharedRect   fullRect;
    SharedRect   workRect;
    uint32_t     dpiX = 96;
    uint32_t     dpiY = 96;
    bool         isPrimary = false;
};

inline std::string compute_aspect_ratio_string(int32_t width, int32_t height) {
    if (width <= 0 || height <= 0) return "16:9";
    const int32_t g = std::gcd(width, height);
    return std::to_string(width / g) + ":" + std::to_string(height / g);
}

enum class AspectFitMode : int {
    Fit16x9  = 0,  // 16:9 nativo centralizado no slot (nenhum menu cortado em qualquer jogo de PC)
    Fit16x10 = 1,  // 16:10 do Steam Deck centralizado no slot (visão vertical mais alta, interface limpa)
    Fit21x9  = 2,  // Ultrawide 21:9 centralizado no slot (ótimo para 2P em cima/embaixo)
    Fit4x3   = 3,  // 4:3 clássico centralizado no slot (máximo preenchimento vertical ainda em paisagem)
    FillSlot = 4,  // Preenchimento bruto de 100% do slot (use Ctrl+M ao vivo no jogo para o modo de menu 16:9)
};

inline const char* aspect_fit_mode_name(AspectFitMode m) {
    switch (m) {
        case AspectFitMode::Fit16x9:  return "16:9 Sem Cortes (Recomendado)";
        case AspectFitMode::Fit16x10: return "16:10 Expandido (Steam Deck)";
        case AspectFitMode::Fit21x9:  return "21:9 Ultrawide (Cima/Baixo)";
        case AspectFitMode::Fit4x3:   return "4:3 Max. Vertical";
        case AspectFitMode::FillSlot: return "Preencher Slot (Tela Cheia)";
    }
    return "16:9 Sem Cortes (Recomendado)";
}

inline bool is_aspect_menu_risky(int32_t width, int32_t height) {
    if (width <= 0 || height <= 0) return false;
    const double ratio = static_cast<double>(width) / static_cast<double>(height);
    return (ratio < 1.25 || ratio > 2.50);
}

inline SharedRect fit_rect_to_aspect(const SharedRect& slot, AspectFitMode mode) {
    if (!slot.valid() || mode == AspectFitMode::FillSlot) return slot;

    int32_t num = 16;
    int32_t den = 9;
    switch (mode) {
        case AspectFitMode::Fit16x9:  num = 16; den = 9;  break;
        case AspectFitMode::Fit16x10: num = 16; den = 10; break;
        case AspectFitMode::Fit21x9:  num = 21; den = 9;  break;
        case AspectFitMode::Fit4x3:   num = 4;  den = 3;  break;
        case AspectFitMode::FillSlot: return slot;
    }

    int32_t outW = slot.width;
    int32_t outH = slot.height;
    const int64_t lhs = static_cast<int64_t>(slot.width) * den;
    const int64_t rhs = static_cast<int64_t>(slot.height) * num;

    if (lhs > rhs) {
        // O slot é mais largo que a proporção alvo (ex.: 2560x720 -> 1280x720 para 16:9)
        outH = slot.height;
        outW = static_cast<int32_t>((static_cast<int64_t>(slot.height) * num) / den);
        outW = std::clamp(outW & ~1, std::min<int32_t>(160, slot.width), slot.width);
    } else if (lhs < rhs) {
        // O slot é mais alto que a proporção alvo (ex.: 1280x1440 -> 1280x720 para 16:9)
        outW = slot.width;
        outH = static_cast<int32_t>((static_cast<int64_t>(slot.width) * den) / num);
        outH = std::clamp(outH & ~1, std::min<int32_t>(120, slot.height), slot.height);
    }

    SharedRect fitted;
    fitted.x      = slot.x + (slot.width - outW) / 2;
    fitted.y      = slot.y + (slot.height - outH) / 2;
    fitted.width  = outW;
    fitted.height = outH;
    return fitted;
}

namespace detail {

inline void append_horizontal_strip(int32_t x, int32_t y, int32_t totalW, int32_t h, int cols, int gap,
                                    std::vector<SharedRect>& out) {
    if (cols <= 0) return;
    const int g = std::max(0, gap);
    const int32_t cellW = (totalW - g * (cols - 1)) / cols;
    int32_t curX = x;
    for (int c = 0; c < cols; ++c) {
        const int32_t w = (c == cols - 1) ? (x + totalW - curX) : cellW;
        out.push_back({curX, y, w, h});
        curX += w + g;
    }
}

inline void append_vertical_strip(int32_t x, int32_t y, int32_t w, int32_t totalH, int rows, int gap,
                                  std::vector<SharedRect>& out) {
    if (rows <= 0) return;
    const int g = std::max(0, gap);
    const int32_t cellH = (totalH - g * (rows - 1)) / rows;
    int32_t curY = y;
    for (int r = 0; r < rows; ++r) {
        const int32_t h = (r == rows - 1) ? (y + totalH - curY) : cellH;
        out.push_back({x, curY, w, h});
        curY += h + g;
    }
}

inline void append_regular_grid(const SharedRect& base, int cols, int rows, int count, int gap,
                                std::vector<SharedRect>& out) {
    if (cols <= 0 || rows <= 0 || count <= 0) return;
    const int g = std::max(0, gap);
    const int32_t cellH = (base.height - g * (rows - 1)) / rows;
    int32_t curY = base.y;
    int placed = 0;
    for (int r = 0; r < rows && placed < count; ++r) {
        const int32_t h = (r == rows - 1) ? (base.y + base.height - curY) : cellH;
        const int rowCols = std::min(cols, count - placed);
        append_horizontal_strip(base.x, curY, base.width, h, rowCols, g, out);
        placed += rowCols;
        curY += h + g;
    }
}

}  // namespace detail

// Divide um único retângulo de monitor em 1..6 (ou N) slots sem sobreposição, usando o layout escolhido.
inline std::vector<SharedRect> compute_single_monitor_rects(
    const SharedRect& base,
    int count,
    MonitorSplitLayout layout = MonitorSplitLayout::Auto,
    int gapPx = 0,
    AspectFitMode aspectMode = AspectFitMode::FillSlot)
{
    std::vector<SharedRect> out;
    if (count <= 0 || !base.valid()) return out;
    out.reserve(static_cast<size_t>(count));

    const int maxSafeGap = std::max(0, std::min(base.width, base.height) / 10);
    const int gap        = std::clamp(gapPx, 0, maxSafeGap);
    if (count == 1) {
        out.push_back(fit_rect_to_aspect(base, aspectMode));
        return out;
    }

    const MonitorSplitLayout eff = resolve_effective_monitor_layout(layout, count);
    const int32_t halfW = (base.width - gap) / 2;
    const int32_t remW  = base.width - gap - halfW;
    const int32_t halfH = (base.height - gap) / 2;
    const int32_t remH  = base.height - gap - halfH;

    switch (eff) {
        case MonitorSplitLayout::Horizontal:
            detail::append_horizontal_strip(base.x, base.y, base.width, base.height, count, gap, out);
            break;

        case MonitorSplitLayout::Vertical:
            detail::append_vertical_strip(base.x, base.y, base.width, base.height, count, gap, out);
            break;

        case MonitorSplitLayout::ThreeTopWide:
            out.push_back({base.x, base.y, base.width, halfH});
            detail::append_horizontal_strip(base.x, base.y + halfH + gap, base.width, remH, count - 1, gap, out);
            break;

        case MonitorSplitLayout::ThreeLeftWide:
            out.push_back({base.x, base.y, halfW, base.height});
            detail::append_vertical_strip(base.x + halfW + gap, base.y, remW, base.height, count - 1, gap, out);
            break;

        case MonitorSplitLayout::FourGrid:
            detail::append_regular_grid(base, 2, 2, count, gap, out);
            break;

        case MonitorSplitLayout::FourTopOneBottomThree:
            out.push_back({base.x, base.y, base.width, halfH});
            detail::append_horizontal_strip(base.x, base.y + halfH + gap, base.width, remH, 3, gap, out);
            break;

        case MonitorSplitLayout::FiveTopTwoBottomThree:
            detail::append_horizontal_strip(base.x, base.y, base.width, halfH, 2, gap, out);
            detail::append_horizontal_strip(base.x, base.y + halfH + gap, base.width, remH, 3, gap, out);
            break;

        case MonitorSplitLayout::FiveTopThreeBottomTwo:
            detail::append_horizontal_strip(base.x, base.y, base.width, halfH, 3, gap, out);
            detail::append_horizontal_strip(base.x, base.y + halfH + gap, base.width, remH, 2, gap, out);
            break;

        case MonitorSplitLayout::FiveLeftOneRightGrid: {
            // 1 slot alto à esquerda (~36% da largura) + grade 2x2 à direita (~64% da largura)
            const int32_t leftW  = (base.width - gap) * 36 / 100;
            const int32_t rightW = base.width - gap - leftW;
            out.push_back({base.x, base.y, leftW, base.height});
            const SharedRect rightArea{base.x + leftW + gap, base.y, rightW, base.height};
            detail::append_regular_grid(rightArea, 2, 2, 4, gap, out);
            break;
        }

        case MonitorSplitLayout::SixGrid3x2:
            if (count <= 6) {
                detail::append_regular_grid(base, 3, 2, count, gap, out);
            } else {
                const int cols = (count + 1) / 2;
                detail::append_regular_grid(base, cols, 2, count, gap, out);
            }
            break;

        case MonitorSplitLayout::SixGrid2x3:
            if (count <= 6) {
                detail::append_regular_grid(base, 2, 3, count, gap, out);
            } else {
                const int rows = (count + 1) / 2;
                detail::append_regular_grid(base, 2, rows, count, gap, out);
            }
            break;

        case MonitorSplitLayout::Auto:
        default:
            detail::append_regular_grid(base, (count <= 4) ? 2 : 3, 2, count, gap, out);
            break;
    }

    if (aspectMode != AspectFitMode::FillSlot) {
        for (auto& r : out) {
            r = fit_rect_to_aspect(r, aspectMode);
        }
    }
    return out;
}

// Motor flexível de divisão em vários monitores:
// Cada jogador pode ser atribuído a QUALQUER monitor conectado, e cada monitor divide de forma independente os seus próprios
// jogadores atribuídos (1..6 jogadores por monitor) usando o MonitorSplitLayout escolhido para aquele monitor!
inline std::vector<SharedRect> compute_multi_monitor_layout(
    const std::vector<int>& playerMonitorIndices,
    const std::vector<MonitorSplitLayout>& perMonitorLayouts,
    const std::vector<MonitorInfo>& monitors,
    bool useWorkArea = false,
    int gapPx = 0,
    AspectFitMode aspectMode = AspectFitMode::FillSlot)
{
    const size_t nPlayers = playerMonitorIndices.size();
    std::vector<SharedRect> out(nPlayers);
    if (nPlayers == 0 || monitors.empty()) return out;

    const int monCount = static_cast<int>(monitors.size());
    std::vector<std::vector<size_t>> grouped(static_cast<size_t>(monCount));
    for (size_t p = 0; p < nPlayers; ++p) {
        const int mi = std::clamp(playerMonitorIndices[p], 0, monCount - 1);
        grouped[static_cast<size_t>(mi)].push_back(p);
    }

    for (int m = 0; m < monCount; ++m) {
        const auto& playersHere = grouped[static_cast<size_t>(m)];
        if (playersHere.empty()) continue;

        const SharedRect base = useWorkArea ? monitors[static_cast<size_t>(m)].workRect
                                            : monitors[static_cast<size_t>(m)].fullRect;
        const MonitorSplitLayout lay =
            (static_cast<size_t>(m) < perMonitorLayouts.size())
                ? perMonitorLayouts[static_cast<size_t>(m)]
                : MonitorSplitLayout::Auto;
        const auto rects = compute_single_monitor_rects(
            base, static_cast<int>(playersHere.size()), lay, gapPx, aspectMode);
        for (size_t k = 0; k < playersHere.size() && k < rects.size(); ++k) {
            out[playersHere[k]] = rects[k];
        }
    }
    return out;
}

inline std::vector<SharedRect> compute_layout_rects(
    LayoutPreset preset,
    int playerCount,
    const std::vector<MonitorInfo>& monitors,
    int primaryMonitorIdx = 0,
    bool useWorkArea = false,
    int gapPx = 0,
    AspectFitMode aspectMode = AspectFitMode::FillSlot)
{
    std::vector<SharedRect> out;
    if (playerCount <= 0 || monitors.empty()) return out;

    const int monIdx = std::clamp(primaryMonitorIdx, 0, static_cast<int>(monitors.size()) - 1);
    const SharedRect base = useWorkArea ? monitors[monIdx].workRect : monitors[monIdx].fullRect;
    const int maxSafeGap = std::max(0, std::min(base.width, base.height) / 10);
    const int gap        = std::clamp(gapPx, 0, maxSafeGap);

    if (preset == LayoutPreset::MultiMonitor) {
        std::vector<int> assignments(static_cast<size_t>(playerCount), 0);
        for (int i = 0; i < playerCount; ++i) {
            assignments[static_cast<size_t>(i)] = i % static_cast<int>(monitors.size());
        }
        return compute_multi_monitor_layout(assignments, {}, monitors, useWorkArea, gap, aspectMode);
    }

    if (playerCount == 1) {
        out.push_back(fit_rect_to_aspect(base, aspectMode));
        return out;
    }

    switch (preset) {
        case LayoutPreset::TwoHorizontal:
            return compute_single_monitor_rects(base, playerCount, MonitorSplitLayout::Horizontal, gap, aspectMode);
        case LayoutPreset::TwoVertical:
            return compute_single_monitor_rects(base, playerCount, MonitorSplitLayout::Vertical, gap, aspectMode);
        case LayoutPreset::ThreeTopWide:
            return compute_single_monitor_rects(base, playerCount, MonitorSplitLayout::ThreeTopWide, gap, aspectMode);
        case LayoutPreset::ThreeLeftWide:
            return compute_single_monitor_rects(base, playerCount, MonitorSplitLayout::ThreeLeftWide, gap, aspectMode);
        case LayoutPreset::FiveTopTwoBottomThree:
            return compute_single_monitor_rects(base, playerCount, MonitorSplitLayout::FiveTopTwoBottomThree, gap, aspectMode);
        case LayoutPreset::SixGrid3x2:
            return compute_single_monitor_rects(base, playerCount, MonitorSplitLayout::SixGrid3x2, gap, aspectMode);
        case LayoutPreset::SixGrid2x3:
            return compute_single_monitor_rects(base, playerCount, MonitorSplitLayout::SixGrid2x3, gap, aspectMode);
        case LayoutPreset::FourGrid:
            return compute_single_monitor_rects(base, playerCount,
                                                (playerCount <= 4) ? MonitorSplitLayout::FourGrid : MonitorSplitLayout::Auto,
                                                gap, aspectMode);
        case LayoutPreset::Custom:
        default: {
            const auto fallback = compute_single_monitor_rects(base, playerCount, MonitorSplitLayout::Auto, gap, AspectFitMode::FillSlot);
            return fallback;
        }
    }
}

}  // namespace sf
