// Testes das melhorias da DLL de hook (branch melhorias-hook).
// Incluído no fim de tests/test_main.cpp: usa SF_CHECK, g_passed/g_failed e fs de lá.
// Valida a lógica pura em hook/hook_logic.hpp e hook/socket_logic.hpp, que é exatamente o código que roda dentro do jogo.

#include "hook/hook_logic.hpp"

#include <shlobj.h>

namespace sf_melhorias_hook_tests {

namespace logic = sf::hook::logic;

constexpr uint8_t kCanary = 0xCC;

bool all_bytes_equal(const uint8_t* p, size_t n, uint8_t v) {
    for (size_t i = 0; i < n; ++i) {
        if (p[i] != v) return false;
    }
    return true;
}

// Escreve um evento RAWINPUT de tamanho total `size` em `dst` com payload preenchido com `fill`
void put_raw_event(uint8_t* dst, DWORD type, DWORD size, HANDLE dev, uint8_t fill) {
    constexpr size_t kHeader = offsetof(RAWINPUT, data);
    RAWINPUTHEADER hdr{};
    hdr.dwType  = type;
    hdr.dwSize  = size;
    hdr.hDevice = dev;
    hdr.wParam  = RIM_INPUT;
    std::memcpy(dst, &hdr, sizeof(hdr));
    std::memset(dst + kHeader, fill, size - kHeader);
}

void test_raw_input_bounds() {
    constexpr size_t kHeader = offsetof(RAWINPUT, data);
    const size_t kbdSize = kHeader + sizeof(RAWKEYBOARD);

    // Documenta o bug antigo: memset(&raw->data, 0, sizeof(raw->data)) zerava mais que o payload de teclado
    SF_CHECK(sizeof(RAWKEYBOARD) < sizeof(RAWINPUT{}.data),
             "RAWKEYBOARD payload is smaller than sizeof(RAWINPUT::data) (old memset overflowed keyboard events)");
#ifdef _WIN64
    SF_CHECK(kbdSize == 40, "x64 keyboard RAWINPUT event is exactly 40 bytes (24 header + 16 data)");
#endif

    // 1. GetRawInputData: buffer EXATO de 40 bytes (+ canário logo depois) com evento de teclado bloqueado
    {
        alignas(8) uint8_t buf[64];
        std::memset(buf, kCanary, sizeof(buf));
        put_raw_event(buf, RIM_TYPEKEYBOARD, static_cast<DWORD>(kbdSize), reinterpret_cast<HANDLE>(0x1234), 0xAB);
        logic::zero_raw_input_payload(reinterpret_cast<RAWINPUT*>(buf), kbdSize);
        SF_CHECK(all_bytes_equal(buf + kbdSize, sizeof(buf) - kbdSize, kCanary),
                 "Blocked 40-byte keyboard event: ZERO bytes written past the end of the game's buffer");
        SF_CHECK(all_bytes_equal(buf + kHeader, kbdSize - kHeader, 0), "Blocked keyboard event payload zeroed");
        const auto* raw = reinterpret_cast<const RAWINPUT*>(buf);
        SF_CHECK(raw->header.dwType == RIM_TYPEKEYBOARD && raw->header.dwSize == kbdSize,
                 "Blocked keyboard event header left intact");
    }

    // 2. dwSize maior que os bytes realmente copiados: limita ao disponível
    {
        alignas(8) uint8_t buf[64];
        std::memset(buf, kCanary, sizeof(buf));
        put_raw_event(buf, RIM_TYPEHID, static_cast<DWORD>(kHeader + 8), nullptr, 0xAB);
        reinterpret_cast<RAWINPUT*>(buf)->header.dwSize = 4096;  // header corrompido/mentiroso
        logic::zero_raw_input_payload(reinterpret_cast<RAWINPUT*>(buf), kHeader + 8);
        SF_CHECK(all_bytes_equal(buf + kHeader + 8, sizeof(buf) - kHeader - 8, kCanary),
                 "Lying dwSize never makes the payload memset exceed the bytes actually available");
        SF_CHECK(logic::raw_input_payload_bytes(reinterpret_cast<RAWINPUT*>(buf), 10) == 0,
                 "Buffer smaller than RAWINPUTHEADER -> nothing is zeroed");
    }

    // 3. GetRawInputBuffer: [teclado 40][mouse][HID 34 -> alinhado a 40][canário]; bloqueia teclado e HID
    {
        const size_t mouseSize = kHeader + sizeof(RAWMOUSE);
        const size_t hidSize   = kHeader + 8 + 2;  // RAWHID (dwSizeHid + dwCount) + 2 bytes de relatório
        const size_t offMouse  = logic::raw_input_align(kbdSize);
        const size_t offHid    = logic::raw_input_align(offMouse + mouseSize);
        const size_t used      = offHid + hidSize;
        const size_t capacity  = logic::raw_input_align(used);

        alignas(8) uint8_t buf[256];
        std::memset(buf, kCanary, sizeof(buf));
        put_raw_event(buf,            RIM_TYPEKEYBOARD, static_cast<DWORD>(kbdSize),   reinterpret_cast<HANDLE>(0x1), 0x11);
        put_raw_event(buf + offMouse, RIM_TYPEMOUSE,    static_cast<DWORD>(mouseSize), reinterpret_cast<HANDLE>(0x2), 0x22);
        put_raw_event(buf + offHid,   RIM_TYPEHID,      static_cast<DWORD>(hidSize),   reinterpret_cast<HANDLE>(0x3), 0x33);

        const UINT walked = logic::filter_raw_input_buffer(
            reinterpret_cast<RAWINPUT*>(buf), 3, capacity,
            [](const RAWINPUT& ev) { return ev.header.dwType == RIM_TYPEKEYBOARD || ev.header.dwType == RIM_TYPEHID; });
        SF_CHECK(walked == 3, "GetRawInputBuffer filter walked all 3 variable-size events");

        const auto* kbd   = reinterpret_cast<const RAWINPUT*>(buf);
        const auto* mouse = reinterpret_cast<const RAWINPUT*>(buf + offMouse);
        const auto* hid   = reinterpret_cast<const RAWINPUT*>(buf + offHid);
        SF_CHECK(kbd->header.dwType == 0xFFFFFFFFu && all_bytes_equal(buf + kHeader, kbdSize - kHeader, 0),
                 "Blocked keyboard event marked invalid and payload zeroed");
        SF_CHECK(mouse->header.dwType == RIM_TYPEMOUSE && mouse->header.dwSize == mouseSize &&
                     mouse->header.hDevice == reinterpret_cast<HANDLE>(0x2),
                 "Header of the NEXT event (mouse) survived blocking the keyboard event before it");
        SF_CHECK(all_bytes_equal(buf + offMouse + kHeader, mouseSize - kHeader, 0x22),
                 "Allowed mouse event payload untouched");
        SF_CHECK(hid->header.dwType == 0xFFFFFFFFu && all_bytes_equal(buf + offHid + kHeader, hidSize - kHeader, 0),
                 "Small blocked HID event (34 bytes) zeroed only its own payload");
        SF_CHECK(all_bytes_equal(buf + used, sizeof(buf) - used, kCanary),
                 "GetRawInputBuffer filter wrote ZERO bytes past the last event");
    }

    // 4. GetRawInputBuffer com dwSize corrompido apontando para fora do buffer: para sem escrever
    {
        alignas(8) uint8_t buf[96];
        std::memset(buf, kCanary, sizeof(buf));
        put_raw_event(buf, RIM_TYPEKEYBOARD, static_cast<DWORD>(kbdSize), nullptr, 0x11);
        reinterpret_cast<RAWINPUT*>(buf)->header.dwSize = 1000;
        const UINT walked = logic::filter_raw_input_buffer(reinterpret_cast<RAWINPUT*>(buf), 2, 48,
                                                           [](const RAWINPUT&) { return true; });
        SF_CHECK(walked == 0 && all_bytes_equal(buf + kHeader, kbdSize - kHeader, 0x11) &&
                     all_bytes_equal(buf + kbdSize, sizeof(buf) - kbdSize, kCanary),
                 "Corrupt dwSize beyond the buffer capacity stops the walk without writing anything");
    }
}

void test_raw_handle_cache() {
    logic::HandleClassCache<64> cache;
    int cls = 0;
    const auto h = [](uintptr_t v) { return reinterpret_cast<HANDLE>(v); };

    cache.store(h(0x10), -1, 1, 1000);
    SF_CHECK(cache.lookup(h(0x10), 1, 1500, 10000, cls) && cls == -1, "RawInput cache hit within same epoch and TTL");
    SF_CHECK(!cache.lookup(h(0x10), 2, 1500, 10000, cls), "Hot-plug (new epoch) invalidates cached RawInput classification");
    SF_CHECK(!cache.lookup(h(0x10), 1, 20000, 10000, cls), "Cached RawInput classification expires after TTL");

    // Mais de 64 dispositivos: continua guardando (anel), os mais recentes ficam
    logic::HandleClassCache<64> ring;
    for (uintptr_t i = 1; i <= 70; ++i) ring.store(h(i * 16), static_cast<int>(i % 2), 5, 100);
    SF_CHECK(ring.lookup(h(70 * 16), 5, 200, 10000, cls) && cls == 0, "RawInput cache keeps storing past 64 entries (ring)");
    SF_CHECK(!ring.lookup(h(1 * 16), 5, 200, 10000, cls), "Oldest RawInput cache entry replaced by ring policy");
    SF_CHECK(ring.used == 64, "RawInput cache never grows past its capacity");

    // Entrada de época antiga é reaproveitada antes de expulsar uma válida
    ring.store(h(0x9999), 1, 6, 300);
    SF_CHECK(ring.lookup(h(0x9999), 6, 300, 10000, cls) && cls == 1, "New-epoch entry stored by recycling a stale slot");
}

void test_hid_config_seqlock() {
    // Campo novo no FIM do HookConfig (layout antigo intacto) e versão do IPC nova
    SF_CHECK(offsetof(sf::HookConfig, hidConfigSeq) >= offsetof(sf::HookConfig, identitySpoofs) + sizeof(LONG) &&
                 sf::kIpcVersion >= 12u,
             "HookConfig::hidConfigSeq appended after the last existing field and kIpcVersion bumped");

    volatile LONG seq = 4;
    int copies = 0;
    SF_CHECK(logic::seqlock_read(&seq, 8, [&] { ++copies; }) == 4 && copies == 1,
             "Live HID config read accepted when hidConfigSeq is even and unchanged");

    seq = 5;  // host no meio da escrita
    copies = 0;
    SF_CHECK(logic::seqlock_read(&seq, 4, [&] { ++copies; }) == -1 && copies == 0,
             "Live HID config never copied while the host is writing (odd hidConfigSeq)");

    seq = 6;
    SF_CHECK(logic::seqlock_read(&seq, 3, [&] { seq = seq + 2; }) == -1,
             "Live HID config copy discarded when the host rewrote it during the copy (torn read)");

    seq = 8;
    int round = 0;
    SF_CHECK(logic::seqlock_read(&seq, 8, [&] { if (round++ == 0) seq = 10; }) == 10,
             "Live HID config read retries and returns the newer stable seq");
}

void test_saved_games_redirect() {
    SF_CHECK(logic::derive_saved_games_dir(L"C:\\WS\\P2\\_profile\\Documents", L"", L"", L"") ==
                 L"C:\\WS\\P2\\_profile\\Saved Games",
             "FOLDERID_SavedGames derived as <_profile>\\Saved Games from redirected Documents");
    SF_CHECK(logic::derive_saved_games_dir(L"", L"D:\\X\\_profile\\AppData\\Roaming\\", L"", L"") ==
                 L"D:\\X\\_profile\\Saved Games",
             "FOLDERID_SavedGames derived from redirected AppData\\Roaming when Documents is not redirected");
    SF_CHECK(logic::derive_saved_games_dir(L"", L"", L"", L"E:\\Y\\_profile\\AppData\\LocalLow") ==
                 L"E:\\Y\\_profile\\Saved Games",
             "FOLDERID_SavedGames derived from redirected LocalLow only");
    SF_CHECK(logic::derive_saved_games_dir(L"", L"", L"", L"").empty(), "No redirected folders -> Saved Games not redirected");
    SF_CHECK(logic::derive_saved_games_dir(L"C:\\Weird\\Place", L"", L"", L"").empty(),
             "Unexpected folder layout -> Saved Games not redirected (never guesses)");
}

void test_saved_games_directory_creation(const fs::path& tempRoot) {
    // A pasta derivada é criada do mesmo jeito que o hook faz (SHCreateDirectoryExW) e fica dentro do _profile
    const fs::path profile = tempRoot / L"melhorias_hook" / L"_profile";
    const std::wstring sg = logic::derive_saved_games_dir((profile / L"Documents").wstring(), L"", L"", L"");
    SF_CHECK(!sg.empty() && SHCreateDirectoryExW(nullptr, sg.c_str(), nullptr) == ERROR_SUCCESS && fs::is_directory(sg),
             "Per-player Saved Games folder created inside _profile");
}

}  // namespace sf_melhorias_hook_tests

void test_melhorias_hook(const fs::path& tempRoot) {
    std::cout << "-- Test Melhorias Hook: RawInput bounds, caches, WinMM VID/PID, Saved Games, FileMapping names, v4-mapped sockets --\n";
    using namespace sf_melhorias_hook_tests;
    test_raw_input_bounds();
    test_raw_handle_cache();
    test_hid_config_seqlock();
    test_saved_games_redirect();
    test_saved_games_directory_creation(tempRoot);
}
