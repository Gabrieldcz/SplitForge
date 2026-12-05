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
// Cache de classificação de dispositivos RawInput (época de hot-plug + validade + substituição em anel)
// ============================================================================
template <size_t N>
struct HandleClassCache {
    struct Entry {
        HANDLE    hDevice = nullptr;
        int       cls     = 0;
        uint32_t  epoch   = 0;
        ULONGLONG tick    = 0;
    };
    Entry  entries[N]{};
    size_t used = 0;
    size_t next = 0;  // próxima posição a ser substituída quando o cache estiver cheio

    // Só acerta se a entrada é da época atual (nenhum hot-plug desde então) e ainda está dentro da validade (ttlMs)
    bool lookup(HANDLE h, uint32_t epoch, ULONGLONG now, ULONGLONG ttlMs, int& outCls) const {
        for (size_t i = 0; i < used; ++i) {
            const Entry& e = entries[i];
            if (e.hDevice == h) {
                if (e.epoch != epoch || now - e.tick > ttlMs) return false;
                outCls = e.cls;
                return true;
            }
        }
        return false;
    }

    void store(HANDLE h, int cls, uint32_t epoch, ULONGLONG now) {
        for (size_t i = 0; i < used; ++i) {
            if (entries[i].hDevice == h) {
                entries[i] = {h, cls, epoch, now};
                return;
            }
        }
        // Reaproveita entradas de épocas antigas antes de expulsar uma válida
        for (size_t i = 0; i < used; ++i) {
            if (entries[i].epoch != epoch) {
                entries[i] = {h, cls, epoch, now};
                return;
            }
        }
        if (used < N) {
            entries[used++] = {h, cls, epoch, now};
            return;
        }
        entries[next] = {h, cls, epoch, now};
        next = (next + 1) % N;
    }

    void clear() {
        used = 0;
        next = 0;
    }
};

// Leitura consistente de dados que o host reescreve ao vivo protegidos por um contador de sequência
// (mesmo esquema do rectSeq/hidConfigSeq: ímpar = escrita em andamento, par = estável).
// copy() copia os dados; a cópia só vale se o seq era par e não mudou durante ela. Retorna o seq usado ou -1.
template <typename Copy>
LONG seqlock_read(const volatile LONG* seq, int maxAttempts, Copy&& copy) {
    for (int attempt = 0; attempt < maxAttempts; ++attempt) {
        const LONG s1 = __atomic_load_n(seq, __ATOMIC_ACQUIRE);
        if ((s1 & 1) != 0) {
            YieldProcessor();
            continue;
        }
        copy();
        __atomic_thread_fence(__ATOMIC_ACQUIRE);  // as cópias terminam antes de reler o seq
        const LONG s2 = __atomic_load_n(seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) return s1;
    }
    return -1;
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
