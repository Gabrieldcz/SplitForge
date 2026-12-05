// Testes das melhorias da DLL de hook (branch melhorias-hook).
// Incluído no fim de tests/test_main.cpp: usa SF_CHECK, g_passed/g_failed e fs de lá.
// Valida a lógica pura em hook/hook_logic.hpp e hook/socket_logic.hpp, que é exatamente o código que roda dentro do jogo.

#include "hook/hook_logic.hpp"
#include "hook/hook_state.hpp"
#include "hook/socket_logic.hpp"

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

void test_small_handle_set() {
    logic::SmallHandleSet<4> set;
    set.insert(1);
    set.insert(2);
    set.insert(2);
    SF_CHECK(set.contains(1) && set.contains(2) && set.used == 2, "Bound-socket set inserts without duplicates");
    set.erase(1);
    SF_CHECK(!set.contains(1) && set.contains(2), "closesocket removes socket from bound-socket set");
    for (uintptr_t v = 10; v < 20; ++v) set.insert(v);
    SF_CHECK(set.used == 4 && set.contains(19), "Bound-socket set stays bounded (ring replacement)");
}

void test_winmm_joy_selection() {
    struct FakeJoy {
        bool     capsOk;
        uint16_t vid, pid;
        bool     connected;
    };
    const FakeJoy devs[] = {
        {true,  0x045E, 0x028E, true},   // 0: Xbox 360 de outro jogador
        {false, 0,      0,      false},  // 1: vazio
        {true,  0x054C, 0x0CE6, false},  // 2: DualSense configurado mas desconectado
        {true,  0x054C, 0x0CE6, true},   // 3: DualSense do jogador, conectado
    };
    auto probe = [&](UINT id, logic::JoyProbeResult& r) {
        if (id >= 4) return;
        r.capsOk    = devs[id].capsOk;
        r.vid       = devs[id].vid;
        r.pid       = devs[id].pid;
        r.connected = devs[id].connected;
    };
    SF_CHECK(logic::select_winmm_joy_id(16, 0x054C, 0x0CE6, probe) == 3,
             "WinMM joyID matched by VID/PID picks the CONNECTED DualSense (id 3), not the XInput slot number");
    SF_CHECK(logic::select_winmm_joy_id(16, 0x045E, 0x028E, probe) == 0, "WinMM joyID matched for Xbox 360 VID/PID");
    SF_CHECK(logic::select_winmm_joy_id(16, 0x1234, 0x5678, probe) == -1, "WinMM: no joystick with player's VID/PID -> unplugged");
    SF_CHECK(logic::select_winmm_joy_id(16, 0, 0, probe) == -1, "WinMM: unknown VID (0) never matches");
    SF_CHECK(logic::select_winmm_joy_id(3, 0x054C, 0x0CE6, probe) == 2,
             "WinMM: only a disconnected match available -> falls back to first VID/PID match");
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

void test_isolated_names() {
    const DWORD pid = 4242;
    SF_CHECK(logic::make_isolated_name(L"MyGameSingleInstanceMapping", 1, pid) == L"MyGameSingleInstanceMapping_SF_P2",
             "Named file mapping isolated with the same _SF_P<n> suffix as mutexes");
    SF_CHECK(logic::make_isolated_name(L"Local\\SplitForge_Cfg_1234", 1, pid).empty(),
             "SplitForge's own IPC mapping (Local\\SplitForge_Cfg_<pid>) is never renamed");
    SF_CHECK(logic::make_isolated_name(L"Global\\SteamOverlayMem", 0, pid).empty(), "Steam overlay mapping never renamed");
    SF_CHECK(logic::make_isolated_name(L"EngineIPC_4242", 0, pid).empty(), "PID-scoped mapping never renamed");
    SF_CHECK(logic::make_isolated_name(L"Foo_SF_P1", 0, pid).empty(), "Already-isolated name is idempotent");
    SF_CHECK(logic::make_isolated_name(L"Local\\GameSingleton", 2, pid) == L"Local\\GameSingleton_SF_P3",
             "Local\\ prefixed game mapping isolated per player");
}

void test_main_hwnd_eval_rate_limit() {
    SF_CHECK(!logic::should_evaluate_main_hwnd(true, WM_SIZE, 1000, 0, 100), "Current main HWND is never re-evaluated");
    SF_CHECK(logic::should_evaluate_main_hwnd(false, WM_SHOWWINDOW, 1000, 999, 100), "WM_SHOWWINDOW always re-evaluates");
    SF_CHECK(!logic::should_evaluate_main_hwnd(false, WM_MOUSEMOVE, 1050, 1000, 100),
             "Input messages within 100 ms do NOT re-run the ~10 user32 calls");
    SF_CHECK(logic::should_evaluate_main_hwnd(false, WM_MOUSEMOVE, 1150, 1000, 100), "Rate-limited re-evaluation after 100 ms");
}

void test_v4_mapped_sockets() {
    sockaddr_storage ss{};
    const int len6 = logic::make_ipv4_endpoint(AF_INET6, 0x0100007Fu, htons(7777), ss);
    logic::Ipv4Endpoint ep{};
    SF_CHECK(len6 == static_cast<int>(sizeof(sockaddr_in6)) &&
                 logic::get_ipv4_endpoint(reinterpret_cast<const sockaddr*>(&ss), len6, ep) &&
                 ep.ipNet == 0x0100007Fu && ep.portNet == htons(7777) && ep.family == AF_INET6,
             "::ffff:127.0.0.1:7777 (DualMode socket) recognized as IPv4 127.0.0.1:7777");

    sockaddr_in6 pure{};
    pure.sin6_family = AF_INET6;
    pure.sin6_addr.s6_addr[15] = 1;  // ::1
    SF_CHECK(!logic::get_ipv4_endpoint(reinterpret_cast<const sockaddr*>(&pure), sizeof(pure), ep),
             "Real IPv6 (::1) is not treated as IPv4");

    sockaddr_in6 any6{};
    any6.sin6_family = AF_INET6;
    any6.sin6_port   = htons(47777);
    uint16_t portNet = 0;
    SF_CHECK(logic::is_v6_unspecified(reinterpret_cast<const sockaddr*>(&any6), sizeof(any6), portNet) && portNet == htons(47777),
             "DualMode wildcard bind [::]:port detected");

    sockaddr_in v4{};
    v4.sin_family      = AF_INET;
    v4.sin_port        = htons(1234);
    v4.sin_addr.s_addr = 0xFFFFFFFFu;
    SF_CHECK(logic::get_ipv4_endpoint(reinterpret_cast<const sockaddr*>(&v4), sizeof(v4), ep) && ep.family == AF_INET &&
                 ep.ipNet == 0xFFFFFFFFu,
             "Plain sockaddr_in still handled");
    SF_CHECK(!logic::get_ipv4_endpoint(reinterpret_cast<const sockaddr*>(&ss), 8, ep), "Truncated sockaddr rejected");

    // Prova ao vivo: socket DualMode envia para ::ffff:127.0.0.1 e um socket IPv4 recebe (o caminho que o hook agora cobre)
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) {
        SOCKET rx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        SOCKET tx = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
        bool ok = false;
        if (rx != INVALID_SOCKET && tx != INVALID_SOCKET) {
            DWORD off = 0;
            setsockopt(tx, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&off), sizeof(off));
            sockaddr_in rxAddr{};
            rxAddr.sin_family      = AF_INET;
            rxAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            rxAddr.sin_port        = 0;
            int alen = sizeof(rxAddr);
            DWORD toMs = 1000;
            setsockopt(rx, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&toMs), sizeof(toMs));
            if (bind(rx, reinterpret_cast<const sockaddr*>(&rxAddr), sizeof(rxAddr)) == 0 &&
                getsockname(rx, reinterpret_cast<sockaddr*>(&rxAddr), &alen) == 0) {
                sockaddr_storage dst{};
                const int dlen = logic::make_ipv4_endpoint(AF_INET6, rxAddr.sin_addr.s_addr, rxAddr.sin_port, dst);
                const char msg[] = "SFV4MAP";
                if (sendto(tx, msg, sizeof(msg), 0, reinterpret_cast<const sockaddr*>(&dst), dlen) == static_cast<int>(sizeof(msg))) {
                    char got[16]{};
                    ok = recvfrom(rx, got, sizeof(got), 0, nullptr, nullptr) == static_cast<int>(sizeof(msg)) &&
                         std::memcmp(got, msg, sizeof(msg)) == 0;
                }
            }
        }
        if (rx != INVALID_SOCKET) closesocket(rx);
        if (tx != INVALID_SOCKET) closesocket(tx);
        WSACleanup();
        SF_CHECK(ok, "v4-mapped IPv6 endpoint built by make_ipv4_endpoint reaches an IPv4 socket on 127.0.0.1");
    }
}

void test_ansi_codepage_conversion() {
    SF_CHECK(logic::acp_to_wide("Software\\SplitForgeDummyVendor") == L"Software\\SplitForgeDummyVendor",
             "ANSI (CP_ACP) -> UTF-16 conversion of ASCII registry path");
    SF_CHECK(logic::wide_to_acp(L"SplitForge-P2") == "SplitForge-P2", "UTF-16 -> ANSI (CP_ACP) for GetUserNameA/GetComputerNameA");
    SF_CHECK(logic::acp_to_wide(nullptr).empty() && logic::acp_to_wide("").empty(), "Empty/null ANSI strings convert to empty");

    // "Configurações" com acento: o caminho *A precisa usar a página ANSI do sistema, igual ao Windows
    const std::wstring accented = L"Configura\u00e7\u00f5es";
    BOOL usedDefault = FALSE;
    char acp[64]{};
    const UINT cp = GetACP();
    const int n = WideCharToMultiByte(CP_ACP, 0, accented.c_str(), -1, acp, sizeof(acp), nullptr,
                                      (cp == CP_UTF8) ? nullptr : &usedDefault);
    if (n > 0 && !usedDefault) {
        SF_CHECK(logic::acp_to_wide(acp) == accented, "Accented ANSI registry/subkey name decoded with CP_ACP (not UTF-8)");
        SF_CHECK(logic::wide_to_acp(accented) == std::string(acp), "Accented name encoded back with CP_ACP");
    }
}

void test_telemetry_batching() {
    volatile LONG shared = 0;
    sf::hook::BatchedCounter c;
    c.add(&shared);
    SF_CHECK(shared == 1, "First telemetry event published immediately to shared memory");
    for (int i = 0; i < 10; ++i) c.add(&shared);
    SF_CHECK(shared + c.pending.load() == 11, "Batched telemetry never loses events (shared + pending == total)");
    c.flush_to(&shared, GetTickCount64());
    SF_CHECK(shared == 11 && c.pending.load() == 0, "Telemetry flush publishes all pending events");
    for (int i = 0; i < 64; ++i) c.add(&shared);
    SF_CHECK(shared > 11 && shared + c.pending.load() == 75, "Telemetry auto-flushes at 64 pending events");

    volatile LONG flag = 1;
    SF_CHECK(sf::hook::load_acquire(&flag) == 1, "load_acquire reads shared LONG without cmpxchg");
}

}  // namespace sf_melhorias_hook_tests

void test_melhorias_hook(const fs::path& tempRoot) {
    std::cout << "-- Test Melhorias Hook: RawInput bounds, caches, WinMM VID/PID, Saved Games, FileMapping names, v4-mapped sockets --\n";
    using namespace sf_melhorias_hook_tests;
    test_raw_input_bounds();
    test_raw_handle_cache();
    test_hid_config_seqlock();
    test_small_handle_set();
    test_winmm_joy_selection();
    test_saved_games_redirect();
    test_saved_games_directory_creation(tempRoot);
    test_isolated_names();
    test_main_hwnd_eval_rate_limit();
    test_v4_mapped_sockets();
    test_ansi_codepage_conversion();
    test_telemetry_batching();
}
