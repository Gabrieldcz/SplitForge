// Testes de campo do DirectNet (jogar online sem Radmin/ZeroTier): o convidado fala com o anfitrião através de uma
// "internet de mentira" que atrasa, perde, embaralha e duplica pacotes, troca a porta como um roteador (NAT) e pode
// ficar muda por alguns segundos. Incluído por test_main.cpp antes de main(): usa SF_CHECK e g_passed/g_failed.

namespace campo_detail {

uint64_t agora_ms() { return GetTickCount64(); }

// Gerador simples e determinístico (cada cenário fica reproduzível)
struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed ? seed : 1) {}
    uint32_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return static_cast<uint32_t>(s);
    }
    double unit() { return (next() & 0xFFFFFF) / double(0x1000000); }
};

struct Condicoes {
    uint32_t atrasoMs     = 0;    // atraso de ida (cada sentido)
    uint32_t variacaoMs   = 0;    // variação aleatória somada ao atraso (embaralha a ordem)
    double   perda        = 0.0;  // fração de pacotes perdidos
    double   duplicado    = 0.0;  // fração de pacotes entregues duas vezes
};

// Internet simulada entre convidados (lado "de fora") e o anfitrião. Cada convidado ganha uma porta de saída
// própria, como um roteador com NAT: o anfitrião só vê 127.0.0.1:<porta do mapeamento>.
class InternetFalsa {
public:
    explicit InternetFalsa(uint16_t portaAnfitriao) : hostPort_(portaAnfitriao), rng_(0xC0FFEE) {
        externo_ = sf::net::bind_udp_v4("127.0.0.1", 0, {}, &portaExterna_);
        sf::net::set_nonblocking(externo_);
        thr_ = std::thread([this] { laco(); });
    }
    ~InternetFalsa() {
        parar_ = true;
        if (thr_.joinable()) thr_.join();
        closesocket(externo_);
        for (auto& m : mapas_) closesocket(m.sock);
    }

    uint16_t porta_externa() const { return portaExterna_; }
    void condicoes(const Condicoes& c) { std::lock_guard<std::mutex> lk(mu_); cond_ = c; }
    // Fica muda (perde tudo) pelos próximos ms
    void apagao(uint32_t ms) { std::lock_guard<std::mutex> lk(mu_); apagaoAte_ = agora_ms() + ms; }
    // Perde os próximos n pacotes do tipo dado (o tipo vai aberto no byte 3 do cabeçalho)
    void perder_tipo(uint8_t tipo, int n) { std::lock_guard<std::mutex> lk(mu_); perderTipo_[tipo] += n; }
    // O roteador troca a porta de todos os convidados (renovação do NAT)
    void trocar_portas() { std::lock_guard<std::mutex> lk(mu_); trocarPortas_ = true; }
    uint64_t perdidos() const { return perdidos_.load(); }
    uint64_t entregues() const { return entregues_.load(); }

private:
    struct Mapa {
        sockaddr_in convidado{};
        SOCKET      sock = INVALID_SOCKET;  // porta de saída em direção ao anfitrião
    };
    struct Agendado {
        uint64_t             quando = 0;
        SOCKET               sock   = INVALID_SOCKET;
        sockaddr_in          dst{};
        std::vector<uint8_t> dados;
    };

    bool decidir_perda(const uint8_t* p, int n) {
        // Chamado com mu_ travado
        if (agora_ms() < apagaoAte_) return true;
        if (n > 3) {
            auto it = perderTipo_.find(p[3]);
            if (it != perderTipo_.end() && it->second > 0) {
                --it->second;
                return true;
            }
        }
        return rng_.unit() < cond_.perda;
    }

    void agendar(SOCKET s, const sockaddr_in& dst, const uint8_t* p, int n) {
        std::lock_guard<std::mutex> lk(mu_);
        if (decidir_perda(p, n)) {
            ++perdidos_;
            return;
        }
        const int copias = (rng_.unit() < cond_.duplicado) ? 2 : 1;
        for (int c = 0; c < copias; ++c) {
            Agendado a;
            a.quando = agora_ms() + cond_.atrasoMs + (cond_.variacaoMs ? rng_.next() % (cond_.variacaoMs + 1) : 0);
            a.sock   = s;
            a.dst    = dst;
            a.dados.assign(p, p + n);
            fila_.push_back(std::move(a));
        }
    }

    void laco() {
        uint8_t buf[65536];
        sockaddr_in hostAddr{};
        hostAddr.sin_family = AF_INET;
        hostAddr.sin_port   = htons(hostPort_);
        inet_pton(AF_INET, "127.0.0.1", &hostAddr.sin_addr);
        while (!parar_) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (trocarPortas_) {
                    trocarPortas_ = false;
                    for (auto& m : mapas_) {
                        closesocket(m.sock);
                        m.sock = sf::net::bind_udp_v4("127.0.0.1", 0, {}, nullptr);
                        sf::net::set_nonblocking(m.sock);
                    }
                }
            }
            fd_set r;
            FD_ZERO(&r);
            FD_SET(externo_, &r);
            for (auto& m : mapas_) FD_SET(m.sock, &r);
            timeval tv{0, 1000};
            select(0, &r, nullptr, nullptr, &tv);

            // Convidado -> anfitrião
            if (FD_ISSET(externo_, &r)) {
                for (int i = 0; i < 64; ++i) {
                    sockaddr_in from{};
                    int fl = sizeof(from);
                    const int n = recvfrom(externo_, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                                           reinterpret_cast<sockaddr*>(&from), &fl);
                    if (n <= 0) break;
                    Mapa* m = nullptr;
                    for (auto& x : mapas_) {
                        if (x.convidado.sin_port == from.sin_port && x.convidado.sin_addr.s_addr == from.sin_addr.s_addr) m = &x;
                    }
                    if (!m) {
                        Mapa nm;
                        nm.convidado = from;
                        nm.sock      = sf::net::bind_udp_v4("127.0.0.1", 0, {}, nullptr);
                        sf::net::set_nonblocking(nm.sock);
                        mapas_.push_back(nm);
                        m = &mapas_.back();
                    }
                    agendar(m->sock, hostAddr, buf, n);
                }
            }
            // Anfitrião -> convidado
            for (auto& m : mapas_) {
                if (!FD_ISSET(m.sock, &r)) continue;
                for (int i = 0; i < 64; ++i) {
                    const int n = recv(m.sock, reinterpret_cast<char*>(buf), sizeof(buf), 0);
                    if (n <= 0) break;
                    agendar(externo_, m.convidado, buf, n);
                }
            }
            // Entrega o que já venceu
            std::vector<Agendado> prontos;
            {
                std::lock_guard<std::mutex> lk(mu_);
                const uint64_t t = agora_ms();
                for (auto it = fila_.begin(); it != fila_.end();) {
                    if (it->quando <= t) {
                        prontos.push_back(std::move(*it));
                        it = fila_.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            for (auto& a : prontos) {
                sendto(a.sock, reinterpret_cast<const char*>(a.dados.data()), static_cast<int>(a.dados.size()), 0,
                       reinterpret_cast<const sockaddr*>(&a.dst), sizeof(a.dst));
                ++entregues_;
            }
        }
    }

    uint16_t                hostPort_;
    SOCKET                  externo_      = INVALID_SOCKET;
    uint16_t                portaExterna_ = 0;
    std::vector<Mapa>       mapas_;
    std::list<Agendado>     fila_;
    std::mutex              mu_;
    Condicoes               cond_;
    Rng                     rng_;
    uint64_t                apagaoAte_    = 0;
    bool                    trocarPortas_ = false;
    std::map<uint8_t, int>  perderTipo_;
    std::atomic<bool>       parar_{false};
    std::atomic<uint64_t>   perdidos_{0};
    std::atomic<uint64_t>   entregues_{0};
    std::thread             thr_;
};

// Servidor de eco TCP (várias conexões ao mesmo tempo) e UDP numa porta do "jogo" do anfitrião
class EcoServidor {
public:
    explicit EcoServidor(uint16_t porta) {
        tcp_ = sf::net::bind_tcp_listener_v4("127.0.0.1", porta, 16, nullptr);
        udp_ = sf::net::bind_udp_v4("127.0.0.1", porta, {}, nullptr);
        ok_  = (tcp_ != INVALID_SOCKET && udp_ != INVALID_SOCKET);
        thr_ = std::thread([this] { laco(); });
    }
    ~EcoServidor() {
        parar_ = true;
        if (thr_.joinable()) thr_.join();
        for (auto& t : clientes_) if (t.joinable()) t.join();
        if (tcp_ != INVALID_SOCKET) closesocket(tcp_);
        if (udp_ != INVALID_SOCKET) closesocket(udp_);
    }
    bool ok() const { return ok_; }
    // Origens (IP) de onde chegaram datagramas UDP: o anfitrião deve ver o IP virtual do convidado
    std::set<std::string> origens_udp() { std::lock_guard<std::mutex> lk(mu_); return origens_; }

private:
    void laco() {
        uint8_t buf[65536];
        while (!parar_) {
            fd_set r;
            FD_ZERO(&r);
            if (tcp_ != INVALID_SOCKET) FD_SET(tcp_, &r);
            if (udp_ != INVALID_SOCKET) FD_SET(udp_, &r);
            timeval tv{0, 20000};
            if (select(0, &r, nullptr, nullptr, &tv) <= 0) continue;
            if (tcp_ != INVALID_SOCKET && FD_ISSET(tcp_, &r)) {
                SOCKET c = accept(tcp_, nullptr, nullptr);
                if (c != INVALID_SOCKET) {
                    clientes_.emplace_back([c, this] {
                        u_long bloqueante = 0;  // o socket aceito herda o modo não bloqueante do de escuta
                        ioctlsocket(c, FIONBIO, &bloqueante);
                        DWORD to = 500;
                        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
                        char b[16384];
                        while (!parar_) {
                            const int n = recv(c, b, sizeof(b), 0);
                            if (n == 0) break;
                            if (n < 0) {
                                if (WSAGetLastError() == WSAETIMEDOUT) continue;
                                break;
                            }
                            int s = 0;
                            while (s < n) {
                                const int w = send(c, b + s, n - s, 0);
                                if (w <= 0) break;
                                s += w;
                            }
                        }
                        shutdown(c, SD_SEND);
                        closesocket(c);
                    });
                }
            }
            if (udp_ != INVALID_SOCKET && FD_ISSET(udp_, &r)) {
                sockaddr_in from{};
                int fl = sizeof(from);
                const int n = recvfrom(udp_, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                                       reinterpret_cast<sockaddr*>(&from), &fl);
                if (n > 0) {
                    char ip[INET_ADDRSTRLEN]{};
                    inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        origens_.insert(ip);
                    }
                    sendto(udp_, reinterpret_cast<const char*>(buf), n, 0, reinterpret_cast<sockaddr*>(&from), fl);
                }
            }
        }
    }
    SOCKET                   tcp_ = INVALID_SOCKET;
    SOCKET                   udp_ = INVALID_SOCKET;
    bool                     ok_  = false;
    std::atomic<bool>        parar_{false};
    std::thread              thr_;
    std::vector<std::thread> clientes_;
    std::mutex               mu_;
    std::set<std::string>    origens_;
};

// Conecta em ip:porta, manda `total` bytes e confere o eco byte a byte. Devolve ms gastos ou -1 em falha.
long long eco_tcp(const char* ip, uint16_t porta, size_t total, uint32_t limiteMs, std::string* motivo) {
    SOCKET c = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    DWORD to = 250;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port   = htons(porta);
    inet_pton(AF_INET, ip, &a.sin_addr);
    const uint64_t t0 = agora_ms();
    if (connect(c, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
        if (motivo) *motivo = "connect falhou";
        closesocket(c);
        return -1;
    }
    std::vector<uint8_t> dados(total);
    for (size_t i = 0; i < total; ++i) dados[i] = static_cast<uint8_t>((i * 131 + 7) ^ (i >> 9));
    std::vector<uint8_t> volta;
    volta.reserve(total);
    size_t enviado = 0;
    u_long nb = 1;
    ioctlsocket(c, FIONBIO, &nb);
    uint8_t rb[16384];
    bool falhou = false;
    while (volta.size() < total) {
        if (agora_ms() - t0 > limiteMs) {
            if (motivo) *motivo = "tempo esgotado com " + std::to_string(volta.size()) + "/" + std::to_string(total) + " bytes de volta";
            falhou = true;
            break;
        }
        if (enviado < total) {
            const int w = send(c, reinterpret_cast<const char*>(dados.data() + enviado),
                               static_cast<int>(std::min<size_t>(16384, total - enviado)), 0);
            if (w > 0) enviado += static_cast<size_t>(w);
        }
        const int r = recv(c, reinterpret_cast<char*>(rb), sizeof(rb), 0);
        if (r > 0) {
            volta.insert(volta.end(), rb, rb + r);
        } else if (r == 0) {
            if (motivo) *motivo = "conexão fechada com " + std::to_string(volta.size()) + "/" + std::to_string(total) + " bytes";
            falhou = true;
            break;
        } else if (WSAGetLastError() != WSAEWOULDBLOCK) {
            if (motivo) *motivo = "erro " + std::to_string(WSAGetLastError()) + " com " + std::to_string(volta.size()) + " bytes";
            falhou = true;
            break;
        } else {
            Sleep(1);
        }
    }
    // Fecha do nosso lado e espera o FIN do outro (prova que o fechamento atravessa o túnel)
    if (!falhou) {
        shutdown(c, SD_SEND);
        bool fin = false;
        while (agora_ms() - t0 <= limiteMs) {
            const int r = recv(c, reinterpret_cast<char*>(rb), sizeof(rb), 0);
            if (r == 0) { fin = true; break; }
            if (r < 0 && WSAGetLastError() != WSAEWOULDBLOCK) break;
            Sleep(2);
        }
        if (!fin) {
            if (motivo) *motivo = "dados ok, mas o fechamento (FIN) não chegou";
            falhou = true;
        }
    }
    closesocket(c);
    if (falhou) return -1;
    if (volta != dados) {
        if (motivo) *motivo = "bytes diferentes no eco";
        return -1;
    }
    return static_cast<long long>(agora_ms() - t0);
}

// Manda n datagramas por ip:porta e conta quantos ecos voltam
int eco_udp(const char* ip, uint16_t porta, int n, size_t tamanho, uint32_t esperaMs) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sf::net::set_socket_buffers(s, 1024 * 1024);  // só lê depois de mandar tudo: o buffer padrão (64 KB) transbordaria
    DWORD to = 50;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port   = htons(porta);
    inet_pton(AF_INET, ip, &a.sin_addr);
    std::vector<char> pkt(tamanho, 'u');
    std::set<int> vistos;
    for (int i = 0; i < n; ++i) {
        std::memcpy(pkt.data(), &i, sizeof(i));
        sendto(s, pkt.data(), static_cast<int>(pkt.size()), 0, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        Sleep(5);
    }
    const uint64_t t0 = agora_ms();
    std::vector<char> rb(tamanho + 64);
    while (agora_ms() - t0 < esperaMs) {
        const int r = recv(s, rb.data(), static_cast<int>(rb.size()), 0);
        if (r >= static_cast<int>(sizeof(int)) && static_cast<size_t>(r) == tamanho) {
            int id = 0;
            std::memcpy(&id, rb.data(), sizeof(id));
            vistos.insert(id);
            if (static_cast<int>(vistos.size()) == n) break;
        }
    }
    closesocket(s);
    return static_cast<int>(vistos.size());
}

struct Portas {
    uint16_t steam;
    uint16_t jogo;
};

sf::DirectTunnelConfig cfg_anfitriao(const Portas& p) {
    sf::DirectTunnelConfig c;
    c.tunnelPort            = 0;
    c.steamPort             = p.steam;
    c.photonNamePort        = 0;
    c.photonMasterPort      = 0;
    c.photonGamePort        = 0;
    c.photonTcpNamePort     = 0;
    c.photonTcpMasterPort   = 0;
    c.photonTcpGamePort     = 0;
    c.gamePort              = p.jogo;
    c.probeExternalNat      = false;
    c.tryUpnpMap            = false;
    c.deliverLocalBroadcast = false;
    return c;
}

sf::DirectTunnelConfig cfg_convidado(const Portas& p, bool comJogo) {
    sf::DirectTunnelConfig c = cfg_anfitriao(p);
    c.steamPort              = static_cast<uint16_t>(p.steam + 1);
    c.gamePort               = comJogo ? p.jogo : 0;
    c.bindLocalhostGameProxy = false;
    return c;
}

// Convite que aponta só para a internet falsa (como se o anfitrião estivesse do outro lado do mundo)
sf::DirectInvite convite_pela_internet(const sf::DirectTunnel& host, uint16_t portaExterna, uint16_t jogo) {
    sf::DirectInvite inv{};
    sf::DirectNat::decode_direct_invite(host.get_status().inviteCode, inv);
    inv.hostIpv6.clear();
    inv.hostLanIpv4.clear();
    inv.hostIpv4 = "127.0.0.1";
    inv.v4Port   = portaExterna;
    inv.v6Port   = portaExterna;
    inv.gamePort = jogo;
    return inv;
}

bool esperar_conexao(const sf::DirectTunnel& g, uint32_t limiteMs, uint64_t* ms = nullptr) {
    const uint64_t t0 = agora_ms();
    while (agora_ms() - t0 < limiteMs) {
        const auto st = g.get_status();
        if (st.connected && st.localSlot >= 2) {
            if (ms) *ms = agora_ms() - t0;
            return true;
        }
        Sleep(20);
    }
    return false;
}

void cenario_internet(const char* nome, const Condicoes& cond, const Portas& p, size_t bytesTcp, uint32_t limiteTcpMs) {
    sf::DirectTunnel host, guest;
    std::string err;
    EcoServidor eco(p.jogo);
    SF_CHECK(eco.ok(), std::string(nome) + ": servidor de eco do jogo no anfitrião");
    if (!host.start_host(cfg_anfitriao(p), &err)) {
        SF_CHECK(false, std::string(nome) + ": anfitrião abriu a sala: " + err);
        return;
    }
    InternetFalsa net(host.get_status().boundV4Port);
    net.condicoes(cond);
    SF_CHECK(guest.start_guest(convite_pela_internet(host, net.porta_externa(), p.jogo), cfg_convidado(p, true), &err),
             std::string(nome) + ": convidado iniciou");
    uint64_t msCon = 0;
    const bool con = esperar_conexao(guest, 8000, &msCon);
    SF_CHECK(con, std::string(nome) + ": convidado conectou pela internet");
    if (!con) return;

    std::string motivo;
    const long long ms = eco_tcp("127.10.0.1", p.jogo, bytesTcp, limiteTcpMs, &motivo);
    SF_CHECK(ms >= 0, std::string(nome) + ": " + std::to_string(bytesTcp / 1024) + " KB por TCP ida e volta, íntegros (" + motivo + ")");

    // Várias conexões TCP ao mesmo tempo (o Photon e muitos jogos abrem mais de uma)
    std::atomic<int> okPar{0};
    std::vector<std::thread> ts;
    for (int i = 0; i < 4; ++i) {
        ts.emplace_back([&] {
            if (eco_tcp("127.10.0.1", p.jogo, 64 * 1024, limiteTcpMs, nullptr) >= 0) ++okPar;
        });
    }
    for (auto& t : ts) t.join();
    SF_CHECK(okPar.load() == 4, std::string(nome) + ": 4 conexões TCP simultâneas (" + std::to_string(okPar.load()) + "/4 ok)");

    const int udpOk = eco_udp("127.10.0.1", p.jogo, 100, 200, 3000);
    // Ida e volta passam pela perda duas vezes; exige o esperado com folga
    const int minimo = static_cast<int>(100 * (1.0 - cond.perda) * (1.0 - cond.perda) * 0.85);
    SF_CHECK(udpOk >= minimo, std::string(nome) + ": UDP do jogo ida e volta (" + std::to_string(udpOk) + "/100, mínimo " +
                                  std::to_string(minimo) + ")");
    const auto origens = eco.origens_udp();
    SF_CHECK(origens.count("127.10.0.2") == 1, std::string(nome) + ": o jogo do anfitrião vê o convidado como 127.10.0.2");

    const auto gs = guest.get_status();
    std::cout << "  [" << nome << "] conectou em " << msCon << " ms; TCP " << (bytesTcp / 1024) << " KB em " << ms
              << " ms; UDP " << udpOk << "/100; ping " << gs.rttMs << " ms; perdidos na rede " << net.perdidos() << "\n";
    guest.stop();
    host.stop();
}

void test_directnet_campo() {
    std::cout << "-- Teste de campo: DirectNet pela internet simulada (atraso, perda, NAT, quedas) --\n";
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    // 1. Internet boa (fibra, mesmo país) e internet ruim (Wi-Fi fraco, outro estado)
    {
        Condicoes boa;
        boa.atrasoMs   = 20;
        boa.variacaoMs = 5;
        boa.perda      = 0.01;
        cenario_internet("internet boa", boa, Portas{48101, 48110}, 1024 * 1024, 20000);
    }
    {
        Condicoes ruim;
        ruim.atrasoMs   = 90;
        ruim.variacaoMs = 60;
        ruim.perda      = 0.05;
        ruim.duplicado  = 0.02;
        cenario_internet("internet ruim", ruim, Portas{48121, 48130}, 256 * 1024, 30000);
    }

    // 2. Pacotes de controle perdidos, soluço de 6 s e troca de porta do roteador
    {
        const Portas p{48141, 48150};
        sf::DirectTunnel host, guest;
        std::string err;
        EcoServidor eco(p.jogo);
        auto hc = cfg_anfitriao(p);
        hc.peerTimeoutMs = 20000;
        SF_CHECK(host.start_host(hc, &err), "controle: anfitrião abriu a sala");
        InternetFalsa net(host.get_status().boundV4Port);
        Condicoes c;
        c.atrasoMs   = 40;
        c.variacaoMs = 10;
        net.condicoes(c);
        auto gc = cfg_convidado(p, true);
        gc.peerTimeoutMs = 20000;
        guest.start_guest(convite_pela_internet(host, net.porta_externa(), p.jogo), gc, &err);
        const bool con = esperar_conexao(guest, 8000);
        SF_CHECK(con, "controle: conectou");
        if (con) {
            std::string m1, m2, m3;
            net.perder_tipo(sf::direct_msg::TcpOpen, 1);
            SF_CHECK(eco_tcp("127.10.0.1", p.jogo, 8 * 1024, 8000, &m1) >= 0,
                     "conexão TCP abre mesmo perdendo o pedido de abertura (" + m1 + ")");
            net.perder_tipo(sf::direct_msg::TcpOpenAck, 1);
            SF_CHECK(eco_tcp("127.10.0.1", p.jogo, 8 * 1024, 8000, &m2) >= 0,
                     "conexão TCP abre mesmo perdendo a confirmação de abertura (" + m2 + ")");
            net.perder_tipo(sf::direct_msg::TcpClose, 1);
            SF_CHECK(eco_tcp("127.10.0.1", p.jogo, 8 * 1024, 8000, &m3) >= 0,
                     "fechamento TCP chega mesmo perdendo o aviso de fechamento (" + m3 + ")");

            // Soluço de 6 s no meio de uma transferência (Wi-Fi, troca de antena do celular)
            std::string m4;
            std::thread soluco([&] {
                Sleep(300);
                net.apagao(6000);
            });
            const long long ms = eco_tcp("127.10.0.1", p.jogo, 512 * 1024, 30000, &m4);
            soluco.join();
            SF_CHECK(ms >= 0, "conexão TCP sobrevive a 6 s sem internet no meio (" + m4 + ")");
            SF_CHECK(guest.get_status().connected, "a sessão continua de pé depois do soluço de 6 s");

            // O roteador do convidado troca a porta (NAT renovado): a sessão tem que seguir com o mesmo IP virtual
            const uint8_t slotAntes = guest.get_status().localSlot;
            net.trocar_portas();
            Sleep(200);
            std::string m5;
            const long long ms5 = eco_tcp("127.10.0.1", p.jogo, 32 * 1024, 15000, &m5);
            SF_CHECK(ms5 >= 0, "depois de o roteador trocar a porta, TCP volta a funcionar (" + m5 + ")");
            const auto hs = host.get_status();
            SF_CHECK(hs.peers.size() == 1 && hs.peers[0].slot == slotAntes && guest.get_status().localSlot == slotAntes,
                     "depois da troca de porta o convidado continua com o mesmo IP virtual e sem amigo fantasma (" +
                         std::to_string(hs.peers.size()) + " par(es))");
            std::cout << "  [controle] troca de porta: TCP voltou em " << ms5 << " ms\n";
        }
        guest.stop();
        host.stop();
    }

    // 3. Oito amigos pela internet ao mesmo tempo
    {
        const Portas p{48161, 48170};
        sf::DirectTunnel host;
        std::string err;
        SF_CHECK(host.start_host(cfg_anfitriao(p), &err), "oito amigos: anfitrião abriu a sala");
        InternetFalsa net(host.get_status().boundV4Port);
        Condicoes c;
        c.atrasoMs = 30;
        c.perda    = 0.02;
        net.condicoes(c);
        std::vector<std::unique_ptr<sf::DirectTunnel>> gs;
        for (int i = 0; i < 8; ++i) {
            gs.push_back(std::make_unique<sf::DirectTunnel>());
            auto gc = cfg_convidado(p, false);
            gs.back()->start_guest(convite_pela_internet(host, net.porta_externa(), 0), gc, &err);
        }
        std::set<int> slots;
        const uint64_t t0 = agora_ms();
        while (agora_ms() - t0 < 10000) {
            slots.clear();
            for (auto& g : gs) {
                const auto st = g->get_status();
                if (st.connected) slots.insert(st.localSlot);
            }
            if (slots.size() == 8) break;
            Sleep(50);
        }
        SF_CHECK(slots.size() == 8 && *slots.begin() == 2 && *slots.rbegin() == 9,
                 "oito amigos conectados, cada um com seu IP virtual (" + std::to_string(slots.size()) + "/8)");
        // Um amigo sai e outro entra: o lugar dele é reaproveitado sem esperar
        gs[3]->stop();
        auto extra = std::make_unique<sf::DirectTunnel>();
        auto gc = cfg_convidado(p, false);
        extra->start_guest(convite_pela_internet(host, net.porta_externa(), 0), gc, &err);
        const bool entrou = esperar_conexao(*extra, 20000);
        SF_CHECK(entrou, "com a sala cheia, um amigo sai e outro consegue entrar no lugar dele");
        for (auto& g : gs) g->stop();
        extra->stop();
        host.stop();
    }

    // 4. Pacote UDP grande (alguns jogos mandam o estado do mundo em datagramas de 1,2 a 4 KB)
    {
        const Portas p{48181, 48190};
        sf::DirectTunnel host, guest;
        std::string err;
        EcoServidor eco(p.jogo);
        host.start_host(cfg_anfitriao(p), &err);
        InternetFalsa net(host.get_status().boundV4Port);
        guest.start_guest(convite_pela_internet(host, net.porta_externa(), p.jogo), cfg_convidado(p, true), &err);
        if (esperar_conexao(guest, 8000)) {
            SF_CHECK(eco_udp("127.10.0.1", p.jogo, 20, 1200, 2000) == 20, "UDP de 1200 bytes atravessa o túnel");
            const int n4000 = eco_udp("127.10.0.1", p.jogo, 20, 4000, 2000);
            SF_CHECK(n4000 == 20, "UDP de 4000 bytes atravessa o túnel (" + std::to_string(n4000) + "/20)");
            // Antes da correção, nada acima de ~4 KB passava (buffer de 4096 bytes na leitura)
            const int n16k = eco_udp("127.10.0.1", p.jogo, 10, 16000, 2000);
            SF_CHECK(n16k == 10, "UDP de 16000 bytes atravessa o túnel (" + std::to_string(n16k) + "/10)");
        } else {
            SF_CHECK(false, "UDP grande: conectou");
        }
        guest.stop();
        host.stop();
    }

    // 5. Firewall do Windows: leitura certa da política e comando de liberação bem montado (sem pedir UAC aqui)
    {
        const std::wstring exeStr = LR"(C:\Program Files\Split Forge\SplitForge.exe)";
        const std::filesystem::path exe = exeStr;
        const auto fw = sf::PreflightChecker::check_direct_net_firewall(exe);
        SF_CHECK(fw.queried && !fw.profileName.empty(), "firewall: política lida (perfil de rede " + fw.profileName + ")");
        std::cout << "  [firewall] perfil " << fw.profileName << ", ligado " << fw.enabledOnCurrent << ", liberado "
                  << fw.udpAllowed << ", bloqueado " << fw.udpBlocked << ", precisa liberar " << fw.needs_fix() << "\n";
        const std::wstring params = sf::PreflightChecker::direct_net_firewall_fix_params(exe);
        SF_CHECK(params.rfind(LR"(/s /c ")", 0) == 0 &&
                     params.find(LR"(delete rule name=all dir=in program=")" + exeStr + L"\"") != std::wstring::npos &&
                     params.find(LR"(add rule name="SplitForge DirectNet" dir=in action=allow program=")" + exeStr + L"\"") != std::wstring::npos &&
                     params.back() == L'"',
                 "firewall: comando de liberação com o caminho entre aspas (pasta com espaço)");
        sf::DirectNetFirewallState st;
        st.queried = true;
        st.enabledOnCurrent = true;
        SF_CHECK(st.needs_fix(), "firewall ligado e sem regra: avisa");
        st.udpAllowed = true;
        SF_CHECK(!st.needs_fix(), "firewall ligado com regra de liberação: não avisa");
        st.udpBlocked = true;
        SF_CHECK(st.needs_fix(), "regra de bloqueio vence a de liberação: avisa");
        st.enabledOnCurrent = false;
        SF_CHECK(!st.needs_fix(), "firewall desligado: não avisa");
    }

    // 6. Rede de verdade deste PC: o convite real (STUN) e um convidado usando só o IPv6 global
    {
        const Portas p{48201, 48210};
        sf::DirectTunnel host, guest;
        std::string err;
        auto hc = cfg_anfitriao(p);
        hc.probeExternalNat = true;
        hc.tryUpnpMap       = false;
        if (host.start_host(hc, &err)) {
            const auto hs = host.get_status();
            sf::DirectInvite inv{};
            sf::DirectNat::decode_direct_invite(hs.inviteCode, inv);
            std::cout << "  [rede real] " << hs.natProbe.summary << " | v6=" << (inv.hostIpv6.empty() ? "-" : inv.hostIpv6)
                      << " v4=" << (inv.hostIpv4.empty() ? "-" : inv.hostIpv4) << ":" << inv.v4Port
                      << " lan=" << inv.hostLanIpv4 << "\n";
            SF_CHECK(!inv.hostIpv6.empty() || !inv.hostIpv4.empty(), "convite real traz um endereço público do anfitrião");
            if (!inv.hostIpv6.empty()) {
                sf::DirectInvite so6 = inv;
                so6.hostIpv4.clear();
                so6.hostLanIpv4.clear();
                guest.start_guest(so6, cfg_convidado(p, false), &err);
                SF_CHECK(esperar_conexao(guest, 8000), "convidado conecta pelo IPv6 global de verdade");
                SF_CHECK(guest.get_status().activeTransport.find("IPv6") != std::string::npos, "transporte mostrado: IPv6");
                guest.stop();
            }
            if (!inv.hostLanIpv4.empty()) {
                sf::DirectInvite soLan = inv;
                soLan.hostIpv6.clear();
                soLan.hostIpv4.clear();
                guest.start_guest(soLan, cfg_convidado(p, false), &err);
                SF_CHECK(esperar_conexao(guest, 8000), "convidado conecta pelo IP da rede local (mesma casa)");
                guest.stop();
            }
            host.stop();
        } else {
            SF_CHECK(false, "rede real: anfitrião abriu a sala: " + err);
        }
    }
}

}  // namespace campo_detail

void test_directnet_campo() { campo_detail::test_directnet_campo(); }
