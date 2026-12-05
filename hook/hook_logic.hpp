#pragma once

// Lógica pura (sem estado global, sem MinHook) usada pelos hooks da splitforge_hook64.dll.
// Fica em um header separado para os testes unitários validarem exatamente o mesmo código que roda dentro do jogo.

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace sf::hook::logic {

// ============================================================================
// RawInput: zerar eventos bloqueados SEM escrever além do evento real
// ============================================================================

// Bytes de payload de um evento RAWINPUT que podem ser zerados com segurança:
// header.dwSize - sizeof(RAWINPUTHEADER), limitado ao que de fato existe no buffer do jogo.
// (Evento de teclado no x64 tem 40 bytes no total e 16 de dados; HID pode ter menos que sizeof(raw->data)!)
inline size_t raw_input_payload_bytes(const RAWINPUT* raw, size_t availBytes) {
    constexpr size_t kHeader = offsetof(RAWINPUT, data);
    if (!raw || availBytes < kHeader) return 0;
    size_t total = raw->header.dwSize;
    if (total > availBytes) total = availBytes;
    if (total <= kHeader) return 0;
    return total - kHeader;
}

inline void zero_raw_input_payload(RAWINPUT* raw, size_t availBytes) {
    const size_t n = raw_input_payload_bytes(raw, availBytes);
    if (n > 0) {
        std::memset(reinterpret_cast<BYTE*>(raw) + offsetof(RAWINPUT, data), 0, n);
    }
}

// Mesmo alinhamento do NEXTRAWINPUTBLOCK/RAWINPUT_ALIGN do Windows (QWORD no x64, DWORD no x86)
inline uintptr_t raw_input_align(uintptr_t addr) {
#ifdef _WIN64
    constexpr uintptr_t kAlign = 8;
#else
    constexpr uintptr_t kAlign = 4;
#endif
    return (addr + kAlign - 1) & ~(kAlign - 1);
}

// Percorre o buffer do GetRawInputBuffer marcando como inválidos (dwType = 0xFFFFFFFF) e zerando só o payload
// dos eventos que shouldBlock(const RAWINPUT&) mandar bloquear. Nunca lê nem escreve além de capacityBytes
// e para no primeiro header inconsistente. Retorna quantos eventos foram percorridos.
template <typename ShouldBlock>
UINT filter_raw_input_buffer(RAWINPUT* pData, UINT count, size_t capacityBytes, ShouldBlock&& shouldBlock) {
    if (!pData || count == 0 || capacityBytes == 0) return 0;
    constexpr size_t kHeader = offsetof(RAWINPUT, data);
    const uintptr_t base = reinterpret_cast<uintptr_t>(pData);
    const uintptr_t end  = base + capacityBytes;
    uintptr_t cur = base;
    UINT walked = 0;
    for (UINT i = 0; i < count; ++i) {
        if (cur < base || cur + kHeader > end) break;
        auto* raw = reinterpret_cast<RAWINPUT*>(cur);
        const size_t size = raw->header.dwSize;
        if (size < kHeader || cur + size > end) break;
        if (shouldBlock(static_cast<const RAWINPUT&>(*raw))) {
            raw->header.dwType = 0xFFFFFFFFu;
            zero_raw_input_payload(raw, size);
        }
        ++walked;
        cur = raw_input_align(cur + size);
    }
    return walked;
}

// ============================================================================
// Saved Games: pasta "Saved Games" dentro do _profile do jogador
// ============================================================================
inline bool ends_with_ci(std::wstring_view s, std::wstring_view suffix) {
    if (s.size() < suffix.size()) return false;
    return _wcsnicmp(s.data() + (s.size() - suffix.size()), suffix.data(), suffix.size()) == 0;
}

inline std::wstring_view trim_trailing_slashes(std::wstring_view s) {
    while (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) s.remove_suffix(1);
    return s;
}

// Deriva <_profile>\Saved Games a partir das pastas já redirecionadas (Documents, AppData\Roaming, AppData\Local,
// AppData\LocalLow). Retorna vazio se nenhuma delas tiver o formato esperado (aí o Saved Games não é redirecionado).
inline std::wstring derive_saved_games_dir(std::wstring_view documents, std::wstring_view roaming,
                                           std::wstring_view local, std::wstring_view localLow) {
    struct Candidate {
        std::wstring_view path;
        std::wstring_view suffix;
    };
    const Candidate cands[] = {
        {documents, L"\\documents"},
        {roaming,   L"\\appdata\\roaming"},
        {local,     L"\\appdata\\local"},
        {localLow,  L"\\appdata\\locallow"},
    };
    for (const auto& c : cands) {
        const std::wstring_view p = trim_trailing_slashes(c.path);
        if (p.size() > c.suffix.size() && ends_with_ci(p, c.suffix)) {
            std::wstring out(p.substr(0, p.size() - c.suffix.size()));
            out += L"\\Saved Games";
            return out;
        }
    }
    return {};
}

}  // namespace sf::hook::logic
