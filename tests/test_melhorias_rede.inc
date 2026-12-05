// Testes das melhorias de segurança e robustez da rede (DirectNet protocolo v3 + servidor Photon embutido).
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

// "Guest" falso que fala o protocolo v3 na mão, para mandar pacotes forjados/repetidos ao Host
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

    std::vector<uint8_t> seal(uint8_t type, uint64_t ctr, const std::vector<uint8_t>& plain,
                              uint8_t dir = sf::kDirectDirFromGuest) const {
        std::vector<uint8_t> pkt;
        sf::direct_crypto_seal_ex(enc, mac, type, dir, ctr, plain.data(), plain.size(), pkt);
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
        put32(p.data(), sf::direct_msg::HelloMagic);
        put32(p.data() + 4, nonce);
        return send(sf::direct_msg::PunchHello, ctr, p);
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
            uint8_t t = 0, d = 0;
            uint64_t c = 0;
            std::vector<uint8_t> out;
            if (sf::direct_crypto_open_ex(enc, mac, buf, static_cast<size_t>(n), t, d, c, out) &&
                d == sf::kDirectDirFromHost && t == type) {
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

    // 19A. Janela anti-replay (unidade)
    {
        sf::DirectReplayWindow w;
        using V = sf::DirectReplayWindow::Verdict;
        bool ok = w.check_and_update(100) == V::AcceptNewMax;
        ok = ok && w.check_and_update(100) == V::Reject;        // repetido
        ok = ok && w.check_and_update(98) == V::AcceptOld;      // atrasado mas inédito
        ok = ok && w.check_and_update(98) == V::Reject;
        ok = ok && w.check_and_update(105) == V::AcceptNewMax;
        ok = ok && w.check_and_update(40) == V::Reject;         // fora da janela de 64
        ok = ok && w.check_and_update(1000) == V::AcceptNewMax;
        ok = ok && w.check_and_update(105) == V::Reject;
        SF_CHECK(ok, "Janela anti-replay de 64 pacotes aceita atrasados inéditos e recusa repetidos/antigos");
    }

    // 19B. Convite SF3 e recusa clara de convite SF2 antigo
    {
        sf::DirectInvite inv{};
        std::string err;
        const bool okOld = sf::DirectNat::decode_direct_invite(
            "SF2|-|177.1.2.3|47590|47590|192.168.0.2|00112233445566778899aabbccddeeff|47584|5058|0|4", inv, &err);
        SF_CHECK(!okOld && err.find("versão antiga") != std::string::npos,
                 "Convite SF2 antigo recusado com mensagem clara em português: " + err);
    }

    // Host com chave conhecida, expiração curta e portas exclusivas deste teste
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
    hcfg.peerTimeoutMs         = 1500;
    hcfg.keepaliveMs           = 400;
    std::string err;
    const bool hostOk = host.start_host(hcfg, &err);
    SF_CHECK(hostOk, "Host DirectNet de teste iniciado: " + err);
    if (!hostOk) {
        WSACleanup();
        return;
    }
    const auto hs0 = host.get_status();
    SF_CHECK(hs0.inviteCode.rfind("SF3|", 0) == 0, "Host gera convite na versão nova SF3");
    const uint16_t hostPort = hs0.boundV4Port;

    FakePeer g1, g2;
    SF_CHECK(g1.open(hostPort) && g2.open(hostPort), "Guests falsos abriram sockets UDP");
    std::vector<uint8_t> plain;

    // Guest falso 1 entra (slot 2)
    const auto hello1 = g1.hello(0x1111u, 1000);
    const bool ack1 = g1.wait_for(sf::direct_msg::PunchAck, plain, 1500) && plain.size() >= 5 &&
                      get32(plain.data()) == 0x1111u && plain[4] == 2;
    SF_CHECK(ack1, "Guest falso autenticado recebeu PunchAck no slot 2");
    g2.hello(0x2222u, 5000);
    const bool ack2 = g2.wait_for(sf::direct_msg::PunchAck, plain, 1500) && plain.size() >= 5 && plain[4] == 3;
    SF_CHECK(ack2, "Segundo guest falso recebeu o slot 3");

    // 19C. TcpOpen para porta NÃO anunciada é recusado e nunca chega ao serviço local
    {
        uint16_t secretPort = 0;
        SOCKET secret = make_tcp_listener(0, secretPort);
        g1.send(sf::direct_msg::TcpOpen, 1001, tcp_open_plain(5, secretPort));
        const bool gotAck = g1.wait_for(sf::direct_msg::TcpOpenAck, plain, 1500);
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
        g1.send(sf::direct_msg::UdpPacket, 1002, udp_plain(udpSecretPort, "EVIL"));
        g1.send(sf::direct_msg::UdpPacket, 1003, udp_plain(hcfg.steamPort, "STEAM"));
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
        g1.send(sf::direct_msg::TcpOpen, 1004, tcp_open_plain(6, dynPort));
        SOCKET accepted = INVALID_SOCKET;
        if (readable_within(dyn, 1500)) accepted = accept(dyn, nullptr, nullptr);
        SF_CHECK(accepted != INVALID_SOCKET, "TcpOpen para porta dinâmica anunciada chegou ao serviço local");

        // sid repetido não sobrescreve o stream existente; sid com bit do Host vindo do guest é recusado
        const uint64_t refusedBefore = host.get_status().refusedPortPkts;
        g1.send(sf::direct_msg::TcpOpen, 1005, tcp_open_plain(6, dynPort));
        g1.send(sf::direct_msg::TcpOpen, 1006, tcp_open_plain(0x80000007u, dynPort));
        SF_CHECK(!readable_within(dyn, 300), "TcpOpen com sid repetido ou de outro dono não abriu nova conexão");
        SF_CHECK(wait_until([&] { return host.get_status().refusedPortPkts >= refusedBefore + 2; }, 1000),
                 "sid repetido e sid com bit do Host foram contados como recusados");

        // Outro guest (slot 3) não consegue injetar dados no stream do slot 2
        if (accepted != INVALID_SOCKET) {
            g2.send(sf::direct_msg::TcpData, 5001, tcp_data_plain(6, 0, "EVIL"));
            SF_CHECK(!readable_within(accepted, 300), "TcpData de outro slot para o mesmo sid foi ignorado");
            g1.send(sf::direct_msg::TcpData, 1007, tcp_data_plain(6, 0, "GOOD"));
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

    // 19D. Replay: pacote autêntico repetido de outro endereço é descartado e NÃO troca o endpoint do par
    {
        const std::string g1Ep = ":" + std::to_string(g1.port());
        std::vector<uint8_t> ping(8, 0);
        put64(ping.data(), GetTickCount64());
        const auto pingPkt = g1.send(sf::direct_msg::Ping, 2000, ping);
        SF_CHECK(g1.wait_for(sf::direct_msg::Pong, plain, 1500), "Ping legítimo respondido com Pong");

        FakePeer attacker;
        attacker.open(hostPort);
        const uint64_t replaysBefore = host.get_status().droppedReplayPkts;
        attacker.send_raw(pingPkt);                       // replay de pacote de sessão
        attacker.send_raw(hello1);                        // replay do HELLO antigo (contador 1000)
        attacker.send_raw(g1.seal(sf::direct_msg::Ping, 2000, ping));  // mesmo contador, bytes novos
        SF_CHECK(!attacker.wait_for(sf::direct_msg::Pong, plain, 400) &&
                     !attacker.wait_for(sf::direct_msg::PunchAck, plain, 100),
                 "Host não respondeu a nenhum pacote repetido vindo de outro endereço");
        const auto st = host.get_status();
        const std::string ep = endpoint_of_slot(st, 2);
        SF_CHECK(ep.size() > g1Ep.size() && ep.compare(ep.size() - g1Ep.size(), g1Ep.size(), g1Ep) == 0,
                 "Endpoint do slot 2 continua o original após replays (" + ep + ")");
        SF_CHECK(st.droppedReplayPkts >= replaysBefore + 1, "Contador droppedReplayPkts registrou o replay");

        // Pacote refletido (direção do Host) é recusado
        const uint64_t authBefore = host.get_status().droppedAuthPkts;
        attacker.send_raw(attacker.seal(sf::direct_msg::Ping, 999999999999ull, ping, sf::kDirectDirFromHost));
        SF_CHECK(wait_until([&] { return host.get_status().droppedAuthPkts > authBefore; }, 1000),
                 "Pacote com a direção do próprio Host (reflexão) foi recusado");

        // Troca legítima de endereço: HELLO NOVO (contador maior) do mesmo guest move o endpoint
        FakePeer g1b;
        g1b.open(hostPort);
        g1b.hello(0x1111u, 3000);
        const bool moved = g1b.wait_for(sf::direct_msg::PunchAck, plain, 1500) && plain.size() >= 5 && plain[4] == 2;
        const std::string newEp = ":" + std::to_string(g1b.port());
        const std::string ep2 = endpoint_of_slot(host.get_status(), 2);
        SF_CHECK(moved && ep2.size() > newEp.size() && ep2.compare(ep2.size() - newEp.size(), newEp.size(), newEp) == 0,
                 "HELLO com contador maior trocou o endpoint (roaming legítimo) para " + ep2);
        g1b.close();
        attacker.close();
    }

    // 19E. Expiração: 8 slots cheios, 9º recusado; após o silêncio os pares expiram e o slot é reaproveitado
    {
        std::vector<FakePeer> more(6);
        int okCount = 0;
        for (size_t i = 0; i < more.size(); ++i) {
            more[i].open(hostPort);
            more[i].hello(0x3000u + static_cast<uint32_t>(i), 100);
            if (more[i].wait_for(sf::direct_msg::PunchAck, plain, 1500)) ++okCount;
        }
        SF_CHECK(okCount == 6, "Seis guests falsos ocuparam os slots 4..9");
        FakePeer ninth;
        ninth.open(hostPort);
        ninth.hello(0x9999u, 100);
        SF_CHECK(!ninth.wait_for(sf::direct_msg::PunchAck, plain, 400), "Nono amigo recusado com a sala cheia");
        SF_CHECK(!host.get_status().problemMessage.empty(), "Sala cheia virou mensagem para a UI: " +
                                                                 host.get_status().problemMessage);

        const bool expired = wait_until([&] { return host.get_status().peers.empty(); }, 5000);
        SF_CHECK(expired, "Todos os pares em silêncio expiraram (peerTimeoutMs=1500)");
        SF_CHECK(host.get_status().peersExpired >= 8, "Contador peersExpired = " +
                                                          std::to_string(host.get_status().peersExpired));

        ninth.hello(0x9999u, 101);
        const bool reused = ninth.wait_for(sf::direct_msg::PunchAck, plain, 1500) && plain.size() >= 5 && plain[4] == 2;
        SF_CHECK(reused, "Slot 2 liberado e reaproveitado pelo amigo que antes foi recusado");

        // Replay do HELLO de um par já expirado não ressuscita a sessão
        FakePeer ghost;
        ghost.open(hostPort);
        ghost.send_raw(hello1);
        SF_CHECK(!ghost.wait_for(sf::direct_msg::PunchAck, plain, 400), "Replay de HELLO de par expirado recusado");
        ghost.close();
        ninth.close();
        for (auto& m : more) m.close();
    }
    g1.close();
    g2.close();

    const uint64_t t0 = GetTickCount64();
    host.stop();
    const uint64_t stopMs = GetTickCount64() - t0;
    SF_CHECK(stopMs < 3000, "DirectTunnel::stop() terminou em " + std::to_string(stopMs) + " ms (< 3 s)");

    // 19F. Guest real percebe que o Host sumiu (status.connected=false, hostLost e mensagem)
    {
        sf::DirectTunnel h2, gst;
        sf::DirectTunnelConfig c2 = hcfg;
        c2.steamPort     = 47851;
        c2.sessionKeyHex.clear();
        bool ok = h2.start_host(c2, &err);
        sf::DirectInvite inv{};
        ok = ok && sf::DirectNat::decode_direct_invite(h2.get_status().inviteCode, inv);
        sf::DirectTunnelConfig gc = c2;
        gc.steamPort              = 47861;
        gc.bindLocalhostGameProxy = false;
        ok = ok && gst.start_guest(inv, gc, &err);
        const bool conn = ok && wait_until([&] { return gst.get_status().connected; }, 3000);
        SF_CHECK(conn, "Guest real conectou ao Host de teste: " + err);
        // Sessão ativa não expira: o keepalive mantém tudo vivo por mais que peerTimeoutMs
        Sleep(2200);
        SF_CHECK(gst.get_status().connected && h2.get_status().connected,
                 "Keepalive manteve a sessão ativa viva além do peerTimeoutMs");
        h2.stop();
        const bool lost = wait_until([&] {
            const auto s = gst.get_status();
            return !s.connected && s.hostLost && !s.problemMessage.empty();
        }, 5000);
        SF_CHECK(lost, "Guest marcou a desconexão do Host: " + gst.get_status().problemMessage);
        gst.stop();
    }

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
