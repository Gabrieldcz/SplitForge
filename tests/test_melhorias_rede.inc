// Testes das melhorias de segurança e robustez da rede (DirectNet e servidor Photon embutido).
// Incluído por test_main.cpp logo antes de main(): usa SF_CHECK, g_passed/g_failed e o alias fs de lá.

#include <array>
#include <cstring>

namespace melhorias_rede_detail {

constexpr const char* kKeyHex = "00112233445566778899aabbccddeeff";

// Escrita/leitura big-endian e bind UDP em loopback, locais ao teste
inline void put16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v);
}
inline void put32(uint8_t* p, uint32_t v) {
    put16(p, static_cast<uint16_t>(v >> 16));
    put16(p + 2, static_cast<uint16_t>(v));
}
inline void put64(uint8_t* p, uint64_t v) {
    put32(p, static_cast<uint32_t>(v >> 32));
    put32(p + 4, static_cast<uint32_t>(v));
}
inline uint32_t get32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

SOCKET bind_udp_lo(uint16_t port, uint16_t* outPort = nullptr) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port   = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    int len = sizeof(a);
    getsockname(s, reinterpret_cast<sockaddr*>(&a), &len);
    if (outPort) *outPort = ntohs(a.sin_port);
    return s;
}

// Tipos de mensagem do túnel (iguais aos internos do direct_tunnel.cpp)
namespace msg {
constexpr uint8_t  PunchHello = 0x01;
constexpr uint8_t  PunchAck   = 0x02;
constexpr uint8_t  Ping       = 0x03;
constexpr uint8_t  Pong       = 0x04;
constexpr uint8_t  UdpPacket  = 0x10;
constexpr uint8_t  TcpOpen    = 0x20;
constexpr uint8_t  TcpOpenAck = 0x21;
constexpr uint8_t  TcpData    = 0x22;
constexpr uint32_t HelloMagic = 0x5346444Eu;
}  // namespace msg

// "Guest" falso que fala o protocolo do túnel na mão, para mandar pacotes forjados ao Host
struct FakePeer {
    SOCKET                  s = INVALID_SOCKET;
    sockaddr_in             dst{};
    std::array<uint8_t, 32> enc{};
    std::array<uint8_t, 32> mac{};

    bool open(uint16_t hostPort) {
        if (!sf::direct_crypto_derive_keys(kKeyHex, enc, mac)) return false;
        s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) return false;
        sockaddr_in b{};
        b.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &b.sin_addr);
        if (bind(s, reinterpret_cast<const sockaddr*>(&b), sizeof(b)) != 0) return false;
        dst.sin_family = AF_INET;
        dst.sin_port   = htons(hostPort);
        inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
        return true;
    }

    uint16_t port() const {
        sockaddr_in a{};
        int len = sizeof(a);
        getsockname(s, reinterpret_cast<sockaddr*>(&a), &len);
        return ntohs(a.sin_port);
    }

    std::vector<uint8_t> seal(uint8_t type, uint64_t ctr, const std::vector<uint8_t>& plain) const {
        (void)ctr;
        std::vector<uint8_t> pkt;
        sf::direct_crypto_seal(enc, mac, type, plain.data(), plain.size(), pkt);
        return pkt;
    }

    void send_raw(const std::vector<uint8_t>& pkt) const {
        sendto(s, reinterpret_cast<const char*>(pkt.data()), static_cast<int>(pkt.size()), 0,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
    }

    std::vector<uint8_t> send(uint8_t type, uint64_t ctr, const std::vector<uint8_t>& plain) const {
        auto pkt = seal(type, ctr, plain);
        send_raw(pkt);
        return pkt;
    }

    std::vector<uint8_t> hello(uint32_t nonce, uint64_t ctr) const {
        std::vector<uint8_t> p(10, 0);
        put32(p.data(), msg::HelloMagic);
        put32(p.data() + 4, nonce);
        return send(msg::PunchHello, ctr, p);
    }

    // Espera uma mensagem do tipo pedido vinda do Host (ignora pings e outras mensagens)
    bool wait_for(uint8_t type, std::vector<uint8_t>& plain, int timeoutMs) const {
        const uint64_t deadline = GetTickCount64() + static_cast<uint64_t>(timeoutMs);
        while (GetTickCount64() < deadline) {
            fd_set r;
            FD_ZERO(&r);
            FD_SET(s, &r);
            const uint64_t rem = deadline - GetTickCount64();
            timeval tv{static_cast<long>(rem / 1000), static_cast<long>((rem % 1000) * 1000)};
            if (select(0, &r, nullptr, nullptr, &tv) <= 0) return false;
            uint8_t buf[4096];
            const int n = recvfrom(s, reinterpret_cast<char*>(buf), sizeof(buf), 0, nullptr, nullptr);
            if (n <= 0) continue;
            uint8_t t = 0;
            std::vector<uint8_t> out;
            if (sf::direct_crypto_open(enc, mac, buf, static_cast<size_t>(n), t, out) && t == type) {
                plain = std::move(out);
                return true;
            }
        }
        return false;
    }

    void close() {
        if (s != INVALID_SOCKET) closesocket(s);
        s = INVALID_SOCKET;
    }
};

std::vector<uint8_t> tcp_open_plain(uint32_t sid, uint16_t port) {
    std::vector<uint8_t> p(6, 0);
    put32(p.data(), sid);
    put16(p.data() + 4, port);
    return p;
}

std::vector<uint8_t> tcp_data_plain(uint32_t sid, uint32_t seq, const std::string& data) {
    std::vector<uint8_t> p(8 + data.size(), 0);
    put32(p.data(), sid);
    put32(p.data() + 4, seq);
    std::memcpy(p.data() + 8, data.data(), data.size());
    return p;
}

SOCKET make_tcp_listener(uint16_t port, uint16_t& outPort) {
    SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port   = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (l == INVALID_SOCKET || bind(l, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) != 0 || listen(l, 4) != 0) {
        if (l != INVALID_SOCKET) closesocket(l);
        return INVALID_SOCKET;
    }
    int len = sizeof(a);
    getsockname(l, reinterpret_cast<sockaddr*>(&a), &len);
    outPort = ntohs(a.sin_port);
    return l;
}

bool readable_within(SOCKET s, int ms) {
    fd_set r;
    FD_ZERO(&r);
    FD_SET(s, &r);
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    return select(0, &r, nullptr, nullptr, &tv) > 0;
}

template <typename Pred>
bool wait_until(Pred pred, int timeoutMs) {
    const uint64_t deadline = GetTickCount64() + static_cast<uint64_t>(timeoutMs);
    while (GetTickCount64() < deadline) {
        if (pred()) return true;
        Sleep(25);
    }
    return pred();
}

std::string endpoint_of_slot(const sf::DirectTunnelStatus& st, uint8_t slot) {
    for (const auto& p : st.peers) {
        if (p.slot == slot) return p.remoteEndpoint;
    }
    return {};
}

// Datagrama ENet mínimo do Photon: cabeçalho de 12 bytes + 1 comando
std::vector<uint8_t> photon_datagram(uint8_t cmdType, uint8_t channel, const std::vector<uint8_t>& cmdBody,
                                     uint32_t relSeq) {
    const uint32_t cmdLen = static_cast<uint32_t>(12 + cmdBody.size());
    std::vector<uint8_t> d(12 + cmdLen, 0);
    d[0] = 0xFF; d[1] = 0xFF;  // peerId ainda não atribuído
    d[2] = 0x00;
    d[3] = 1;
    d[12] = cmdType;
    d[13] = channel;
    d[14] = 1;
    put32(d.data() + 16, cmdLen);
    put32(d.data() + 20, relSeq);
    if (!cmdBody.empty()) std::memcpy(d.data() + 24, cmdBody.data(), cmdBody.size());
    return d;
}

std::vector<uint8_t> photon_fragment_body(uint32_t totalLen, uint32_t fragCount, uint32_t fragNum, size_t chunk) {
    std::vector<uint8_t> b(20 + chunk, 0x5A);
    put32(b.data() + 0, 1);         // startSeq
    put32(b.data() + 4, fragCount);
    put32(b.data() + 8, fragNum);
    put32(b.data() + 12, totalLen);
    put32(b.data() + 16, fragNum * static_cast<uint32_t>(chunk));  // offset
    return b;
}

}  // namespace melhorias_rede_detail

void test_melhorias_rede(const fs::path& tempRoot) {
    using namespace melhorias_rede_detail;
    (void)tempRoot;
    std::cout << "-- Test 19: Melhorias de rede (anti-replay, portas anunciadas, expiração, limites do Photon) --\n";

    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    // Host com chave conhecida e portas exclusivas deste teste
    sf::DirectTunnel host;
    sf::DirectTunnelConfig hcfg;
    hcfg.tunnelPort            = 0;
    hcfg.steamPort             = 47811;
    hcfg.photonNamePort        = 35158;
    hcfg.photonMasterPort      = 35155;
    hcfg.photonGamePort        = 35156;
    hcfg.photonTcpNamePort     = 34633;
    hcfg.photonTcpMasterPort   = 34630;
    hcfg.photonTcpGamePort     = 34631;
    hcfg.gamePort              = 0;
    hcfg.probeExternalNat      = false;
    hcfg.tryUpnpMap            = false;
    hcfg.deliverLocalBroadcast = false;
    hcfg.sessionKeyHex         = kKeyHex;
    std::string err;
    const bool hostOk = host.start_host(hcfg, &err);
    SF_CHECK(hostOk, "Host DirectNet de teste iniciado: " + err);
    if (!hostOk) {
        WSACleanup();
        return;
    }
    const auto hs0 = host.get_status();
    const uint16_t hostPort = hs0.boundV4Port;

    FakePeer g1, g2;
    SF_CHECK(g1.open(hostPort) && g2.open(hostPort), "Guests falsos abriram sockets UDP");
    std::vector<uint8_t> plain;

    // Guest falso 1 entra (slot 2)
    const auto hello1 = g1.hello(0x1111u, 1000);
    const bool ack1 = g1.wait_for(msg::PunchAck, plain, 1500) && plain.size() >= 5 &&
                      get32(plain.data()) == 0x1111u && plain[4] == 2;
    SF_CHECK(ack1, "Guest falso autenticado recebeu PunchAck no slot 2");
    g2.hello(0x2222u, 5000);
    const bool ack2 = g2.wait_for(msg::PunchAck, plain, 1500) && plain.size() >= 5 && plain[4] == 3;
    SF_CHECK(ack2, "Segundo guest falso recebeu o slot 3");

    // 19C. TcpOpen para porta NÃO anunciada é recusado e nunca chega ao serviço local
    {
        uint16_t secretPort = 0;
        SOCKET secret = make_tcp_listener(0, secretPort);
        g1.send(msg::TcpOpen, 1001, tcp_open_plain(5, secretPort));
        const bool gotAck = g1.wait_for(msg::TcpOpenAck, plain, 1500);
        SF_CHECK(gotAck && plain.size() >= 5 && get32(plain.data()) == 5 && plain[4] == 0,
                 "TcpOpen para porta local não anunciada (" + std::to_string(secretPort) + ") recusado com OpenAck=0");
        SF_CHECK(!readable_within(secret, 300), "Serviço local não anunciado não recebeu nenhuma conexão pelo túnel");
        SF_CHECK(host.get_status().refusedPortPkts >= 1, "Contador refusedPortPkts registrou a recusa");
        closesocket(secret);

        // UDP para porta não anunciada também é descartado; para a porta do Steam é entregue
        uint16_t udpSecretPort = 0;
        SOCKET udpSecret = bind_udp_lo(0, &udpSecretPort);
        SOCKET steamRx   = bind_udp_lo(hcfg.steamPort);
        auto udp_plain = [](uint16_t dstPort, const std::string& payload) {
            std::vector<uint8_t> p(5 + payload.size(), 0);
            put16(p.data(), 40000);
            put16(p.data() + 2, dstPort);
            p[4] = 0;
            std::memcpy(p.data() + 5, payload.data(), payload.size());
            return p;
        };
        g1.send(msg::UdpPacket, 1002, udp_plain(udpSecretPort, "EVIL"));
        g1.send(msg::UdpPacket, 1003, udp_plain(hcfg.steamPort, "STEAM"));
        SF_CHECK(udpSecret != INVALID_SOCKET && !readable_within(udpSecret, 300),
                 "UDP do guest para porta local não anunciada foi descartado");
        bool steamGot = false;
        if (steamRx != INVALID_SOCKET && readable_within(steamRx, 1000)) {
            char b[64]{};
            steamGot = recv(steamRx, b, sizeof(b), 0) == 5 && std::memcmp(b, "STEAM", 5) == 0;
        }
        SF_CHECK(steamGot, "UDP do guest para a porta anunciada do Steam continua sendo entregue");
        if (udpSecret != INVALID_SOCKET) closesocket(udpSecret);
        if (steamRx != INVALID_SOCKET) closesocket(steamRx);

        // Porta anunciada em tempo de execução (add_dynamic_game_port) passa a ser aceita
        uint16_t dynPort = 0;
        SOCKET dyn = make_tcp_listener(0, dynPort);
        host.add_dynamic_game_port(dynPort);
        g1.send(msg::TcpOpen, 1004, tcp_open_plain(6, dynPort));
        SOCKET accepted = INVALID_SOCKET;
        if (readable_within(dyn, 1500)) accepted = accept(dyn, nullptr, nullptr);
        SF_CHECK(accepted != INVALID_SOCKET, "TcpOpen para porta dinâmica anunciada chegou ao serviço local");

        // sid repetido não sobrescreve o stream existente; sid com bit do Host vindo do guest é recusado
        const uint64_t refusedBefore = host.get_status().refusedPortPkts;
        g1.send(msg::TcpOpen, 1005, tcp_open_plain(6, dynPort));
        g1.send(msg::TcpOpen, 1006, tcp_open_plain(0x80000007u, dynPort));
        SF_CHECK(!readable_within(dyn, 300), "TcpOpen com sid repetido ou de outro dono não abriu nova conexão");
        SF_CHECK(wait_until([&] { return host.get_status().refusedPortPkts >= refusedBefore + 2; }, 1000),
                 "sid repetido e sid com bit do Host foram contados como recusados");

        // Outro guest (slot 3) não consegue injetar dados no stream do slot 2
        if (accepted != INVALID_SOCKET) {
            g2.send(msg::TcpData, 5001, tcp_data_plain(6, 0, "EVIL"));
            SF_CHECK(!readable_within(accepted, 300), "TcpData de outro slot para o mesmo sid foi ignorado");
            g1.send(msg::TcpData, 1007, tcp_data_plain(6, 0, "GOOD"));
            bool good = false;
            if (readable_within(accepted, 1500)) {
                char b[16]{};
                good = recv(accepted, b, sizeof(b), 0) == 4 && std::memcmp(b, "GOOD", 4) == 0;
            }
            SF_CHECK(good, "TcpData do dono do stream entregue normalmente");
            closesocket(accepted);
        }
        closesocket(dyn);
    }

    g1.close();
    g2.close();

    host.stop();

    // 19G. Photon: fragmento de peer não conectado não aloca, limite de peers, teto global e eco limitado
    {
        sf::photon::PhotonLocalServer srv;
        sf::photon::PhotonServerConfig pc;
        pc.nameServerPort    = 35258;
        pc.masterServerPort  = 35255;
        pc.gameServerPort    = 35256;
        pc.bindAltUdpPorts   = false;
        pc.enableTcp         = false;
        pc.bindScope         = sf::photon::PhotonBindScope::LoopbackOnly;
        pc.maxPeersPerServer = 4;
        pc.echoPerSecond     = 5;
        std::string perr;
        const bool started = srv.start(pc, &perr);
        SF_CHECK(started, "Servidor Photon de teste iniciado: " + perr);
        if (started) {
            SF_CHECK(srv.get_stats().bindAddress == "127.0.0.1", "Photon em LoopbackOnly escuta só em 127.0.0.1");
            sockaddr_in dst{};
            dst.sin_family = AF_INET;
            dst.sin_port   = htons(pc.nameServerPort);
            inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
            auto sendp = [&](SOCKET s, const std::vector<uint8_t>& d) {
                sendto(s, reinterpret_cast<const char*>(d.data()), static_cast<int>(d.size()), 0,
                       reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
            };
            auto new_udp = [] {
                SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                DWORD to = 300;
                setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
                return s;
            };

            // Fragmento de 1 MB de quem nunca mandou Connect: nenhum PeerState, nenhum byte reservado
            SOCKET stranger = new_udp();
            sendp(stranger, photon_datagram(8, 0, photon_fragment_body(1024 * 1024, 2, 0, 32), 1));
            Sleep(300);
            const auto s1 = srv.get_stats();
            SF_CHECK(s1.fragmentBytesInUse == 0 && s1.connectedPeers == 0,
                     "Fragmento de peer não conectado não criou estado nem reservou memória");

            // Seis clientes mandam Connect; só 4 viram peers (limite por servidor)
            std::vector<SOCKET> clients;
            for (int i = 0; i < 6; ++i) {
                clients.push_back(new_udp());
                sendp(clients.back(), photon_datagram(2, 0xFF, std::vector<uint8_t>(32, 0), 1));
            }
            const bool limited = wait_until([&] {
                const auto s = srv.get_stats();
                return s.connectedPeers == 4 && s.refusedDatagrams >= 3;
            }, 2000);
            SF_CHECK(limited, "Photon respeitou o limite de 4 peers (" +
                                  std::to_string(srv.get_stats().connectedPeers) + " peers)");

            // Peer conectado pode remontar; a memória entra e sai do teto global
            sendp(clients[0], photon_datagram(8, 0, photon_fragment_body(1024 * 1024, 2, 0, 32), 2));
            const bool charged = wait_until([&] { return srv.get_stats().fragmentBytesInUse == 1024 * 1024; }, 2000);
            SF_CHECK(charged, "Fragmento de peer conectado reservou exatamente 1 MB no teto global");
            sendp(clients[0], photon_datagram(4, 0xFF, {}, 3));  // Disconnect
            const bool released = wait_until([&] { return srv.get_stats().fragmentBytesInUse == 0; }, 2000);
            SF_CHECK(released, "Memória de remontagem devolvida quando o peer saiu");

            // Eco 0x7D para origem desconhecida limitado por segundo (não vira refletor)
            SOCKET pinger = new_udp();
            uint8_t probe[16];
            std::memset(probe, 0x7D, sizeof(probe));
            for (int i = 0; i < 40; ++i) {
                sendto(pinger, reinterpret_cast<const char*>(probe), 16, 0,
                       reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
            }
            int echoes = 0;
            char eb[64];
            while (recvfrom(pinger, eb, sizeof(eb), 0, nullptr, nullptr) == 16) ++echoes;
            SF_CHECK(echoes >= 1 && echoes <= 8, "Eco 0x7D limitado para origem desconhecida (" +
                                                     std::to_string(echoes) + " de 40 respondidos)");

            closesocket(pinger);
            closesocket(stranger);
            for (SOCKET c : clients) closesocket(c);
            srv.stop();
        }
    }

    WSACleanup();
}
