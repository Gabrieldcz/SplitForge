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

}  // namespace sf::hook::logic
