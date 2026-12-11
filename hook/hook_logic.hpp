#pragma once

// Lógica pura (sem estado global, sem MinHook) usada pelos hooks da splitforge_hook64.dll.
// Fica em um header separado para os testes unitários validarem exatamente o mesmo código que roda dentro do jogo.

#include <atomic>
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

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
// Conjunto pequeno de handles (sockets já tratados), com substituição em anel quando cheio
// ============================================================================
template <size_t N>
struct SmallHandleSet {
    uintptr_t items[N]{};
    size_t    used = 0;
    size_t    next = 0;

    bool contains(uintptr_t v) const {
        for (size_t i = 0; i < used; ++i) {
            if (items[i] == v) return true;
        }
        return false;
    }

    void insert(uintptr_t v) {
        if (contains(v)) return;
        if (used < N) {
            items[used++] = v;
            return;
        }
        items[next] = v;
        next = (next + 1) % N;
    }

    void erase(uintptr_t v) {
        for (size_t i = 0; i < used; ++i) {
            if (items[i] == v) {
                items[i] = items[used - 1];
                --used;
                if (next >= used && used > 0) next = 0;
                if (used == 0) next = 0;
                return;
            }
        }
    }
};

// ============================================================================
// WinMM: casar o joyID físico pelo VID/PID do jogador (a numeração do winmm NÃO é a do slot XInput)
// ============================================================================
struct JoyProbeResult {
    bool     capsOk    = false;
    uint16_t vid       = 0;  // JOYCAPS::wMid
    uint16_t pid       = 0;  // JOYCAPS::wPid
    bool     connected = false;
};

// probe(UINT id, JoyProbeResult&) consulta joyGetDevCaps/joyGetPosEx. Retorna o primeiro joyID conectado com o
// VID/PID do jogador; se nenhum estiver conectado, o primeiro com VID/PID igual; senão -1.
// Posição do controle do jogador entre os controles do MESMO modelo (VID/PID no caminho HID) que o SplitForge
// distribuiu: o próprio (allowed) e os dos outros jogadores (blocked).
inline int same_model_hid_ordinal(std::wstring_view allowedLower, const std::vector<std::wstring>& blockedLower,
                                  uint16_t vid, uint16_t pid) {
    if (vid == 0 || allowedLower.empty()) return 0;
    static constexpr wchar_t kHex[] = L"0123456789abcdef";
    std::wstring token = L"vid_xxxx&pid_xxxx";
    for (int i = 0; i < 4; ++i) {
        token[4 + i]  = kHex[(vid >> (12 - 4 * i)) & 0xF];
        token[13 + i] = kHex[(pid >> (12 - 4 * i)) & 0xF];
    }
    if (allowedLower.find(token) == std::wstring_view::npos) return 0;
    // Todos os processos veem o mesmo conjunto (o próprio + os dos outros), então a ordem é a mesma em todos
    int before = 0;
    for (const auto& other : blockedLower) {
        if (other.find(token) == std::wstring::npos || other == allowedLower) continue;
        if (std::wstring_view(other) < allowedLower) ++before;
    }
    return before;
}

template <typename Probe>
int select_winmm_joy_id(UINT numDevs, uint16_t vid, uint16_t pid, Probe&& probe, int sameModelOrdinal = 0) {
    if (vid == 0) return -1;
    if (numDevs > 16) numDevs = 16;
    // Com controles do mesmo modelo, cada jogador fica com o joyID da sua posição entre eles (antes todos pegavam o 1º)
    int connected[16];
    int all[16];
    int nConnected = 0, nAll = 0;
    for (UINT id = 0; id < numDevs; ++id) {
        JoyProbeResult r{};
        probe(id, r);
        if (!r.capsOk || r.vid != vid || r.pid != pid) continue;
        all[nAll++] = static_cast<int>(id);
        if (r.connected) connected[nConnected++] = static_cast<int>(id);
    }
    if (sameModelOrdinal < 0) sameModelOrdinal = 0;
    if (sameModelOrdinal < nConnected) return connected[sameModelOrdinal];
    if (sameModelOrdinal < nAll) return all[sameModelOrdinal];
    if (nConnected > 0) return connected[0];
    return nAll > 0 ? all[0] : -1;
}

// ============================================================================
// SHGetFolderPath redirecionado: cópia do caminho do jogador para o buffer do jogo (MAX_PATH)
// ============================================================================
enum class RedirectCopy { Ok, UseOriginal, Fail };

// shortFn(wstring_view) -> std::wstring: nome curto 8.3 do caminho (GetShortPathNameW), vazio se não houver
template <typename ShortFn>
RedirectCopy copy_redirect_path_w(std::wstring_view mapped, wchar_t* out, size_t outChars, ShortFn&& shortFn) {
    if (!out || outChars == 0) return RedirectCopy::Fail;
    auto put = [&](std::wstring_view p) {
        if (p.empty() || p.size() >= outChars) return false;
        std::memcpy(out, p.data(), p.size() * sizeof(wchar_t));
        out[p.size()] = L'\0';
        return true;
    };
    // Nunca devolve um caminho cortado (o jogo gravaria numa pasta errada): tenta o nome curto 8.3, senão falha
    if (put(mapped)) return RedirectCopy::Ok;
    const std::wstring shortPath = shortFn(mapped);
    if (put(shortPath)) return RedirectCopy::Ok;
    return RedirectCopy::Fail;
}

template <typename ShortFn>
RedirectCopy copy_redirect_path_a(std::wstring_view mapped, char* out, size_t outChars, UINT codePage, ShortFn&& shortFn) {
    if (!out || outChars == 0) return RedirectCopy::Fail;
    // Só aceita conversão exata: letra fora da página de código virava "?" (pasta inexistente). Nesses casos e no
    // caminho longo tenta o nome curto 8.3 (só ASCII); senão falha. Nunca cai na pasta real (saves misturados).
    auto put = [&](std::wstring_view p) {
        if (p.empty()) return false;
        const std::wstring z(p);
        BOOL usedDefault = FALSE;
        const bool utf = (codePage == CP_UTF8 || codePage == CP_UTF7);
        const int written = WideCharToMultiByte(codePage, utf ? 0 : WC_NO_BEST_FIT_CHARS, z.c_str(), -1, out,
                                                static_cast<int>(outChars), nullptr, utf ? nullptr : &usedDefault);
        if (written <= 0 || usedDefault) {
            out[0] = '\0';
            return false;
        }
        return true;
    };
    if (put(mapped)) return RedirectCopy::Ok;
    if (put(shortFn(mapped))) return RedirectCopy::Ok;
    return RedirectCopy::Fail;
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

// ============================================================================
// Nomes isolados por jogador (mutex/evento/semáforo/file mapping)
// ============================================================================
inline bool starts_with_ci(std::wstring_view str, std::wstring_view prefix) {
    if (str.size() < prefix.size()) return false;
    return _wcsnicmp(str.data(), prefix.data(), prefix.size()) == 0;
}

// true = NÃO isolar este nome (SO, driver, IPC do SplitForge/Steam, já isolado ou já com escopo de PID)
inline bool should_skip_isolated_name(std::wstring_view rawName, DWORD pid) {
    if (rawName.empty()) return true;

    // Remove o prefixo Local\ ou Global\ ao conferir a lista de permissões de SO/driver
    std::wstring_view body = rawName;
    if (starts_with_ci(body, L"local\\")) {
        body.remove_prefix(6);
    } else if (starts_with_ci(body, L"global\\")) {
        body.remove_prefix(7);
    }
    if (body.empty()) return true;

    // Proteção de idempotência: já isolado pelo SplitForge
    if (body.find(L"_SF_P") != std::wstring_view::npos ||
        body.find(L"_sf_p") != std::wstring_view::npos) {
        return true;
    }

    // Lista de permissões estrita de nomes de SO, CRT, driver de GPU, áudio, DirectX, COM e IPC do SplitForge/Steam
    static constexpr std::wstring_view kSkipPrefixes[] = {
        L"splitforge_",
        L"sm0:",
        L"ctf.",
        L"msctf.",
        L"cicero",
        L"dbwin",
        L"svcctrl",
        L"dxenable",
        L"dxcore",
        L"directsound",
        L"directdraw",
        L"direct3d",
        L"ddraw",
        L"dsound",
        L"dxgi",
        L"d3d",
        L"dcomp",
        L"dwm",
        L"nv_",
        L"nvidia",
        L"nvapi",
        L"nvogl",
        L"amd_",
        L"ati_",
        L"radeon",
        L"igfx",
        L"vulkan",
        L"khronos",
        L"opengl",
        L"wasapi",
        L"mmcss",
        L"audioses",
        L"fmod",
        L"wwise",
        L"xaudio",
        L"openal",
        L"midimapper",
        L"wininet",
        L"raspbfile",
        L"winhttp",
        L"winsock",
        L"mswsock",
        L"tcpip",
        L"netman",
        L"bcrypt",
        L"ncrypt",
        L"schannel",
        L"lsass",
        L"complus",
        L"user32",
        L"apphelp",
        L"crashpad",
        L"breakpad",
        L"sentry",
        L"unitycrashhandler",
        L"easyanticheat",
        L"battleye",
        L"clr_",
        L"cor_",
        L"mscoree",
        L"steam",
        L"valve",
        L"goldberg",
        L"gbe_",
        L"session\\",
        L"basenamedobjects\\",
        L"__",
        // Formas longas de nomes do sistema que começam com uma das palavras curtas abaixo
        L"werreport",
        L"werfault",
        L"wersvc",
        L"werkernel",
        L"epicgames",
        L"epiconline",
        L"eosoverlay",
        L"eossdk",
        L"oledfroot",
        L"olechannel",
        L"perflib",
        L"perfmon",
        L"perfproc",
        L"shellexperience",
        L"shellhw",
        L"intelgfx",
        L"audiosrv",
        L"audioendpoint",
        L"imm32",
        L"rpcss",
        L"wmiprv",
        L"shimcache",
        L"gdiplus",
        L"cryptsvc",
        L"cryptnet",
        L"cryptprotect",
        L"explorerstartup",
    };

    for (const auto& pfx : kSkipPrefixes) {
        if (starts_with_ci(body, pfx)) {
            return true;
        }
    }

    // Palavras curtas do sistema só contam como palavra inteira ("Wave_mapper", "WER-..."): como prefixo solto elas
    // pegavam o mutex de instância única de jogos ("WereworldMutex", "EpicLootGame", "ShellShockLive"), que ficava
    // compartilhado entre os jogadores e fazia a segunda cópia se recusar a abrir
    static constexpr std::wstring_view kSkipWords[] = {
        L"wave", L"wer",  L"ole",  L"epic", L"eos",   L"perf",  L"shell", L"intel", L"audio",    L"imm",
        L"scm",  L"nla",  L"afd",  L"cng",  L"rpc",   L"etw",   L"wmi",   L"zones", L"shim",     L"gdi",
        L"crypt", L"explorer",
    };
    for (const auto& w : kSkipWords) {
        if (!starts_with_ci(body, w)) continue;
        if (body.size() == w.size()) return true;
        const wchar_t next = body[w.size()];
        const bool letra = (next >= L'a' && next <= L'z') || (next >= L'A' && next <= L'Z');
        if (!letra) return true;
    }

    // Objetos já com escopo de PID (ex.: CrashHandler_<PID>, EngineIPC_<PID>) nunca colidem entre instâncias
    const std::wstring pidSuffix = L"_" + std::to_wstring(pid);
    if (body.size() > pidSuffix.size() &&
        body.compare(body.size() - pidSuffix.size(), pidSuffix.size(), pidSuffix) == 0) {
        return true;
    }

    return false;
}

// Nome isolado "<nome>_SF_P<n>" (n começa em 1), ou vazio se o nome não deve ser isolado
inline std::wstring make_isolated_name(std::wstring_view rawName, int playerIndex, DWORD pid) {
    if (should_skip_isolated_name(rawName, pid)) return {};
    std::wstring out(rawName);
    out += L"_SF_P";
    out += std::to_wstring(playerIndex + 1);
    return out;
}

// ============================================================================
// Captura do HWND principal: quando vale a pena reavaliar uma janela
// ============================================================================
inline bool is_main_hwnd_relevant_message(UINT msg) {
    switch (msg) {
        case WM_CREATE:
        case WM_SHOWWINDOW:
        case WM_SIZE:
        case WM_MOVE:
        case WM_WINDOWPOSCHANGED:
        case WM_ACTIVATE:
        case WM_ACTIVATEAPP:
        case WM_SETFOCUS:
        case WM_NCACTIVATE:
        case WM_DISPLAYCHANGE:
            return true;
        default:
            return false;
    }
}

// Janela que já é a principal nunca é reavaliada; mensagens relevantes sempre reavaliam;
// o resto (input, WM_PAINT, WM_TIMER...) reavalia no máximo uma vez a cada minIntervalMs.
inline bool should_evaluate_main_hwnd(bool isCurrentMain, UINT msg, ULONGLONG nowMs, ULONGLONG lastEvalMs,
                                      ULONGLONG minIntervalMs) {
    if (isCurrentMain) return false;
    if (is_main_hwnd_relevant_message(msg)) return true;
    return nowMs - lastEvalMs >= minIntervalMs;
}

// ============================================================================
// Conversão de strings ANSI (CP_ACP) <-> UTF-16 para as APIs *A (o Windows usa a página de código ANSI, não UTF-8)
// ============================================================================
inline std::wstring acp_to_wide(const char* s) {
    if (!s || s[0] == '\0') return {};
    const int needed = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    if (needed <= 1) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s, -1, out.data(), needed);
    out.resize(static_cast<size_t>(needed - 1));
    return out;
}

inline std::string wide_to_acp(std::wstring_view w) {
    if (w.empty()) return {};
    const int needed = WideCharToMultiByte(CP_ACP, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_ACP, 0, w.data(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

// Freio da nova varredura do WinMM quando o controle do jogador some (JOYERR_UNPLUGGED): diz se pode varrer agora.
// A primeira vale na hora (o controle pode só ter trocado de joyID); depois, no máximo uma por segundo. Seguro entre
// threads (o jogo pode ler o joystick de mais de uma).
struct JoyRescanThrottle {
    std::atomic<unsigned long long> lastMs{0};  // 0 = nunca varreu
    bool allow(unsigned long long nowMs) {
        unsigned long long last = lastMs.load(std::memory_order_relaxed);
        if (last != 0 && nowMs - last < 1000) return false;
        return lastMs.compare_exchange_strong(last, nowMs ? nowMs : 1, std::memory_order_relaxed);
    }
};

// Nome exportado pelo user32 para Set/GetWindowLongPtr na arquitetura dada. Em 32 bits as versões "Ptr" são só
// macros do cabeçalho para SetWindowLongW/GetWindowLongW (mesma assinatura, LONG_PTR == LONG).
constexpr const char* window_long_export(bool is64, bool setter, bool ansi) {
    if (is64) {
        return setter ? (ansi ? "SetWindowLongPtrA" : "SetWindowLongPtrW") : (ansi ? "GetWindowLongPtrA" : "GetWindowLongPtrW");
    }
    return setter ? (ansi ? "SetWindowLongA" : "SetWindowLongW") : (ansi ? "GetWindowLongA" : "GetWindowLongW");
}
constexpr bool kHookIs64 = sizeof(void*) == 8;

// DirectInput: o tipo do dispositivo (byte baixo de dwDevType) é um controle de jogo?
// DirectInput 8 usa DI8DEVTYPE_* (0x11..0x1C); o DirectInput 7 e anteriores usam DIDEVTYPE_* (1..4).
constexpr bool di_is_game_controller(DWORD devType) {
    const DWORD t = devType & 0xFFu;
    return t >= 0x14u || t == 4u;  // DI8DEVTYPE_JOYSTICK..SUPPLEMENTAL ou DIDEVTYPE_JOYSTICK do DirectInput 7
}
// Teclado ou mouse (DI8: 0x12/0x13; DirectInput 7: DIDEVTYPE_MOUSE=2, DIDEVTYPE_KEYBOARD=3)
constexpr bool di_is_keyboard_or_mouse(DWORD devType) {
    const DWORD t = devType & 0xFFu;
    return t == 0x12u || t == 0x13u || t == 2u || t == 3u;
}

// Direct3D 9/8 (jogos de ~2000 a ~2012): parâmetros de apresentação pedindo tela cheia exclusiva viram janela.
// Serve para D3DPRESENT_PARAMETERS do d3d9 e do d3d8. Devolve true se mudou algo.
template <typename PresentParams>
bool force_windowed_present_params(PresentParams& pp) {
    if (pp.Windowed) return false;
    pp.Windowed                   = TRUE;
    pp.FullScreen_RefreshRateInHz = 0;  // em janela tem que ser 0
    if constexpr (requires { pp.PresentationInterval; }) {
        // D3D9 em janela só aceita DEFAULT (0), ONE (1) e IMMEDIATE (0x80000000); TWO..FOUR vira ONE
        const auto iv = static_cast<uint32_t>(pp.PresentationInterval);
        if (iv != 0u && iv != 1u && iv != 0x80000000u) pp.PresentationInterval = 1u;
    }
    if constexpr (requires { pp.FullScreen_PresentationInterval; }) {
        pp.FullScreen_PresentationInterval = 0;  // D3D8: em janela tem que ser D3DPRESENT_INTERVAL_DEFAULT
    }
    return true;
}

}  // namespace sf::hook::logic
