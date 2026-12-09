// Rodada de caça a bugs (09/12): cada bug tem um teste aqui que falhava antes da correção.
// Incluído por test_main.cpp antes de main(): usa SF_CHECK e g_passed/g_failed.

#include <shellapi.h>
#include <set>
#include "core/window/window_manager.hpp"
#include "ui/texture_manager.hpp"
#include "ui/ui_logic.hpp"

namespace caca_detail {

bool utf8_valido(const std::string& s) {
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0) > 0 ||
           s.empty();
}

// Bug 1: nome de jogo em Latin-1 no appmanifest (repack/ferramenta de terceiros) fazia o json::dump do cache lançar
// type_error 316 numa thread sem try/catch: o SplitForge fechava sozinho em toda abertura.
void bug01_nome_latin1_no_manifesto(const fs::path& root) {
    const fs::path lib = root / L"bug01_lib";
    fs::create_directories(lib / L"steamapps" / L"common" / L"Poke");
    write_minimal_pe_exe(lib / L"steamapps" / L"common" / L"Poke" / L"Poke.exe", true, 8192);
    {
        std::ofstream acf(lib / L"steamapps" / L"appmanifest_4242001.acf", std::ios::binary);
        acf << "\"AppState\"\n{\n\t\"appid\"\t\t\"4242001\"\n\t\"name\"\t\t\"Pok\xE9mon Fan\"\n"
               "\t\"installdir\"\t\t\"Poke\"\n}\n";
    }
    sf::GameLibrary glib;
    sf::AppSettings st;
    st.autoScanExternalGames = false;
    st.extraSteamLibraries.push_back(lib);
    const fs::path cache = root / L"bug01_cache.json";
    bool lancou = false;
    std::vector<sf::GameEntry> jogos;
    try {
        jogos = glib.scan_all_games(st, cache, true);
    } catch (...) {
        lancou = true;
    }
    SF_CHECK(!lancou, "bug01: varredura com nome Latin-1 no manifesto não derruba o app");
    bool achou = false;
    for (const auto& g : jogos) {
        if (g.steamAppId == 4242001u) achou = utf8_valido(g.name) && g.name.find("mon Fan") != std::string::npos;
    }
    SF_CHECK(achou, "bug01: o jogo aparece com o nome em UTF-8 válido");
    bool cacheOk = false;
    try {
        std::ifstream f(cache);
        cacheOk = !nlohmann::json::parse(f).is_discarded();
    } catch (...) {
    }
    SF_CHECK(cacheOk, "bug01: o cache da biblioteca foi gravado e lê de volta");
}

// Bug 2: um único campo com tipo errado no settings.json (ex.: "steam_account_offset":"2" editado à mão) fazia o
// j.value lançar; o catch devolvia tudo no padrão e o app depois gravava por cima, apagando jogos ocultos, pastas,
// bibliotecas extras e IPs dos amigos.
void bug02_settings_com_campo_de_tipo_errado(const fs::path& root) {
    const fs::path p = root / L"bug02_settings.json";
    {
        std::ofstream f(p, std::ios::binary);
        f << R"({"steam_account_offset":"2","low_power_mode":"sim","hidden_game_ids":["jogo_x"],)"
             R"("remote_peer_ips":["10.0.0.5"],"ui_scale_percent":125})";
    }
    sf::GameLibrary lib;
    sf::AppSettings st;
    lib.load_settings(p, st);
    SF_CHECK(st.hiddenGameIds.size() == 1 && st.hiddenGameIds[0] == "jogo_x",
             "bug02: jogos ocultos sobrevivem a um campo com tipo errado");
    SF_CHECK(st.remotePeerIps.size() == 1, "bug02: IPs dos amigos sobrevivem a um campo com tipo errado");
    SF_CHECK(st.uiScalePercent == 125, "bug02: campos válidos continuam sendo lidos");
    SF_CHECK(st.steamAccountOffset == 0 && st.lowPowerMode, "bug02: campo com tipo errado fica no padrão");

    // Raiz que não é objeto: não pode virar configuração padrão gravada por cima sem guardar o original
    const fs::path p2 = root / L"bug02_lista.json";
    { std::ofstream(p2, std::ios::binary) << "[1,2,3]"; }
    sf::AppSettings st2;
    lib.load_settings(p2, st2);
    std::error_code ec;
    SF_CHECK(fs::exists(root / L"bug02_lista.json.bad", ec), "bug02: arquivo ilegível é guardado como .bad antes de recomeçar");
    SF_CHECK(!st2.coldClientDir.empty() || sf::GameLibrary::autodetect_coldclient_dir().empty(),
             "bug02: com arquivo ilegível o ColdClient ainda é detectado sozinho");
}

// Manda `msg` por um socket TCP já conectado e espera o eco completo (bloqueante com timeout)
bool eco_no_socket(SOCKET c, const std::string& msg, uint32_t limiteMs) {
    if (send(c, msg.data(), static_cast<int>(msg.size()), 0) != static_cast<int>(msg.size())) return false;
    std::string volta;
    const uint64_t t0 = GetTickCount64();
    char b[4096];
    while (volta.size() < msg.size() && GetTickCount64() - t0 < limiteMs) {
        const int r = recv(c, b, sizeof(b), 0);
        if (r > 0) volta.append(b, b + r);
        else if (r == 0) return false;
        else if (WSAGetLastError() != WSAETIMEDOUT) return false;
    }
    return volta == msg;
}

// Bug 3 (regressão de 08/12): uma conexão TCP do jogo que ficava parada mais que o limite de travamento era
// derrubada no PRIMEIRO byte que mandava depois (lastProgressMs velho + bloco novo em voo = "sem progresso").
void bug03_tcp_ocioso_morre_ao_falar(const fs::path&) {
    using namespace campo_detail;
    const Portas p{48301, 48310};
    sf::DirectTunnel host, guest;
    std::string err;
    EcoServidor eco(p.jogo);
    auto hc = cfg_anfitriao(p);
    hc.tcpStallMs = 1500;
    if (!host.start_host(hc, &err)) {
        SF_CHECK(false, "bug03: anfitrião abriu: " + err);
        return;
    }
    InternetFalsa net(host.get_status().boundV4Port);
    auto gc = cfg_convidado(p, true);
    gc.tcpStallMs = 1500;
    guest.start_guest(convite_pela_internet(host, net.porta_externa(), p.jogo), gc, &err);
    if (!esperar_conexao(guest, 8000)) {
        SF_CHECK(false, "bug03: convidado conectou");
        return;
    }
    SOCKET c = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    DWORD to = 300;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port   = htons(p.jogo);
    inet_pton(AF_INET, "127.10.0.1", &a.sin_addr);
    const bool conectou = connect(c, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
    SF_CHECK(conectou && eco_no_socket(c, "oi", 3000),
             "bug03: primeira troca pela conexão TCP (erro " + std::to_string(WSAGetLastError()) + ")");
    Sleep(2500);  // mais que o limite de travamento, sem tráfego
    SF_CHECK(eco_no_socket(c, "de novo", 3000), "bug03: conexão parada volta a falar sem ser derrubada");
    closesocket(c);
    guest.stop();
    host.stop();
}

// Abre anfitrião + convidado pela internet falsa (usado pelos testes de rede desta rodada)
struct ParDireto {
    sf::DirectTunnel host, guest;
    std::unique_ptr<campo_detail::InternetFalsa> net;
    bool ok = false;
    ParDireto(const campo_detail::Portas& p, uint32_t stallMs = 30000) {
        using namespace campo_detail;
        std::string err;
        auto hc = cfg_anfitriao(p);
        hc.tcpStallMs = stallMs;
        if (!host.start_host(hc, &err)) return;
        net = std::make_unique<InternetFalsa>(host.get_status().boundV4Port);
        auto gc = cfg_convidado(p, true);
        gc.tcpStallMs = stallMs;
        guest.start_guest(convite_pela_internet(host, net->porta_externa(), p.jogo), gc, &err);
        ok = esperar_conexao(guest, 8000);
    }
    ~ParDireto() {
        guest.stop();
        host.stop();
    }
};

SOCKET conectar_tcp(const char* ip, uint16_t porta, DWORD rcvTimeoutMs = 300) {
    SOCKET c = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcvTimeoutMs), sizeof(rcvTimeoutMs));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port   = htons(porta);
    inet_pton(AF_INET, ip, &a.sin_addr);
    if (connect(c, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
        closesocket(c);
        return INVALID_SOCKET;
    }
    return c;
}

// Bug 4: com o fechamento pendente e dados ainda sem confirmação, o prazo do fechamento ficava no passado e o
// laço do túnel girava a cada 1 ms (CPU alta) por até 30 s por conexão.
void bug04_laco_de_1ms_no_fechamento(const fs::path&) {
    using namespace campo_detail;
    const Portas p{48321, 48330};
    EcoServidor eco(p.jogo);
    ParDireto par(p);
    if (!par.ok) {
        SF_CHECK(false, "bug04: conectou");
        return;
    }
    SOCKET c = conectar_tcp("127.10.0.1", p.jogo);
    SF_CHECK(c != INVALID_SOCKET && eco_no_socket(c, "aquece", 3000), "bug04: conexão TCP aberta");
    par.net->perder_tipo(sf::direct_msg::TcpAck, 1000000);  // nenhum ACK chega mais: os dados ficam em voo
    par.net->perder_tipo(sf::direct_msg::TcpCloseAck, 1000000);
    const std::string bloco(4096, 'x');
    send(c, bloco.data(), static_cast<int>(bloco.size()), 0);
    shutdown(c, SD_SEND);  // o jogo fecha a escrita: o túnel manda TcpClose e fica esperando a confirmação
    Sleep(400);
    const uint64_t antes = par.guest.get_status().loopPasses;
    Sleep(1000);
    const uint64_t voltas = par.guest.get_status().loopPasses - antes;
    std::cout << "  [bug04] voltas em 1 s: " << voltas << ", host " << par.host.get_status().loopPasses << "\n";
    SF_CHECK(voltas < 250, "bug04: túnel não gira em laço com o fechamento pendente (" + std::to_string(voltas) +
                               " voltas em 1 s)");
    closesocket(c);
}

// Anfitrião com a chave conhecida dos testes de rede (para os convidados falsos que falam o protocolo na mão)
bool abrir_host_chave_conhecida(sf::DirectTunnel& host, uint16_t steamPort, uint16_t gamePort, uint16_t& porta,
                                uint32_t peerTimeoutMs = 15000) {
    sf::DirectTunnelConfig c;
    c.tunnelPort            = 0;
    c.steamPort             = steamPort;
    c.photonNamePort = c.photonMasterPort = c.photonGamePort = 0;
    c.photonTcpNamePort = c.photonTcpMasterPort = c.photonTcpGamePort = 0;
    c.gamePort              = gamePort;
    c.probeExternalNat      = false;
    c.tryUpnpMap            = false;
    c.deliverLocalBroadcast = false;
    c.sessionKeyHex         = melhorias_rede_detail::kKeyHex;
    c.peerTimeoutMs         = peerTimeoutMs;
    c.keepaliveMs           = std::min<uint32_t>(2500, peerTimeoutMs / 3);
    std::string err;
    if (!host.start_host(c, &err)) return false;
    porta = host.get_status().boundV4Port;
    return true;
}

// Bug 5: TcpData/TcpAck para um stream que este lado não conhece eram ignorados em silêncio. Se o "reset" (que só
// ia uma vez) se perdesse, o outro lado ficava com uma conexão fantasma para sempre, ocupando uma das 64 vagas.
void bug05_dados_de_stream_desconhecido_viram_reset(const fs::path&) {
    using namespace melhorias_rede_detail;
    sf::DirectTunnel host;
    uint16_t porta = 0;
    if (!abrir_host_chave_conhecida(host, 48341, 0, porta)) {
        SF_CHECK(false, "bug05: anfitrião abriu");
        return;
    }
    FakePeer g;
    g.open(porta);
    std::vector<uint8_t> plain;
    g.hello(0x5151u, 100);
    SF_CHECK(g.wait_for(sf::direct_msg::PunchAck, plain, 1500), "bug05: convidado falso entrou");
    g.send(sf::direct_msg::TcpData, 101, tcp_data_plain(77, 3, "perdido"));
    bool reset = false;
    const uint64_t t0 = GetTickCount64();
    while (!reset && GetTickCount64() - t0 < 1500) {
        if (!g.wait_for(sf::direct_msg::TcpOpenAck, plain, 300)) continue;
        reset = plain.size() >= 5 && sf::net::rd32(plain.data()) == 77u && plain[4] == 0;
    }
    SF_CHECK(reset, "bug05: dados de um stream desconhecido recebem reset (o outro lado fecha a conexão fantasma)");
    host.stop();
}

// Bug 6: o aviso "Sala cheia" (e o de versão diferente) era gravado no anfitrião e nunca mais apagado: depois que
// um amigo saía e outro entrava normalmente, a tela continuava avisando que a sala estava cheia.
void bug06_aviso_de_sala_cheia_nunca_some(const fs::path&) {
    using namespace melhorias_rede_detail;
    sf::DirectTunnel host;
    uint16_t porta = 0;
    if (!abrir_host_chave_conhecida(host, 48351, 0, porta, 1500)) {
        SF_CHECK(false, "bug06: anfitrião abriu");
        return;
    }
    std::vector<FakePeer> amigos(9);
    std::vector<uint8_t> plain;
    for (int i = 0; i < 8; ++i) {
        amigos[i].open(porta);
        amigos[i].hello(0x6000u + static_cast<uint32_t>(i), 100);
        amigos[i].wait_for(sf::direct_msg::PunchAck, plain, 1500);
    }
    amigos[8].open(porta);
    amigos[8].hello(0x6999u, 100);
    Sleep(300);
    SF_CHECK(!host.get_status().problemMessage.empty(), "bug06: nono amigo gera o aviso de sala cheia");
    // Todos ficam em silêncio e expiram; o nono tenta de novo e entra
    const uint64_t t0 = GetTickCount64();
    while (!host.get_status().peers.empty() && GetTickCount64() - t0 < 5000) Sleep(50);
    amigos[8].hello(0x6999u, 101);
    const bool entrou = amigos[8].wait_for(sf::direct_msg::PunchAck, plain, 1500);
    SF_CHECK(entrou, "bug06: com vaga livre o nono amigo entra");
    SF_CHECK(host.get_status().problemMessage.empty(),
             "bug06: o aviso de sala cheia some quando um amigo entra (estava: " + host.get_status().problemMessage + ")");
    host.stop();
}

// Bug 7: as portas do convite eram lidas com atoi e convertidas para 16 bits: "70000" virava 4464, "-1" virava
// 65535 e "47590abc" passava. Um convite corrompido conectava na porta errada sem nenhum aviso.
void bug07_porta_invalida_no_convite(const fs::path&) {
    const std::string k = "00112233445566778899aabbccddeeff";
    auto conv = [&](const std::string& v4Port, const std::string& steam) {
        return "SF3|-|177.1.2.3|" + v4Port + "|" + v4Port + "|-|" + k + "|" + steam + "|5058|0|0";
    };
    sf::DirectInvite inv{};
    std::string err;
    SF_CHECK(sf::DirectNat::decode_direct_invite(conv("47590", "47584"), inv, &err) && inv.v4Port == 47590,
             "bug07: convite normal continua aceito");
    for (const char* ruim : {"70000", "-1", "47590abc", "", "0x10"}) {
        err.clear();
        const bool aceitou = sf::DirectNat::decode_direct_invite(conv(ruim, "47584"), inv, &err);
        SF_CHECK(!aceitou && !err.empty(), std::string("bug07: porta do anfitrião inválida recusada: \"") + ruim + "\"");
    }
    SF_CHECK(!sf::DirectNat::decode_direct_invite(conv("47590", "99999"), inv, &err),
             "bug07: porta da Steam inválida recusada");
    sf::PunchReturnCode pr{};
    SF_CHECK(!sf::DirectNat::decode_punch_return("SFP|-|177.1.2.3|70000|70000|-", pr),
             "bug07: código de resposta com porta inválida recusado");
}

// Bug 9: o anfitrião numerava os pacotes com UM contador para todos os amigos. Enquanto mandava muito para o amigo B,
// o amigo A via saltos grandes no contador; com um pouco de variação de atraso, pacotes legítimos de A caíam fora da
// janela anti-replay de 64 e eram descartados como "repetidos" (UDP do jogo perdido, TCP reenviando).
void bug09_contador_unico_estreita_janela_anti_replay(const fs::path&) {
    using namespace campo_detail;
    const Portas p{48381, 48390};
    EcoServidor eco(p.jogo);
    sf::DirectTunnel host, ga, gb;
    std::string err;
    if (!host.start_host(cfg_anfitriao(p), &err)) {
        SF_CHECK(false, "bug09: anfitrião abriu");
        return;
    }
    InternetFalsa net(host.get_status().boundV4Port);
    Condicoes c;
    c.atrasoMs   = 15;
    c.variacaoMs = 40;  // embaralha a ordem de chegada
    net.condicoes(c);
    auto ca = cfg_convidado(p, true);
    auto cb = cfg_convidado(p, true);
    cb.steamPort = static_cast<uint16_t>(p.steam + 2);
    ga.start_guest(convite_pela_internet(host, net.porta_externa(), p.jogo), ca, &err);
    if (!esperar_conexao(ga, 8000)) {
        SF_CHECK(false, "bug09: amigo A conectou");
        return;
    }
    gb.start_guest(convite_pela_internet(host, net.porta_externa(), p.jogo), cb, &err);
    if (!esperar_conexao(gb, 8000)) {
        SF_CHECK(false, "bug09: amigo B conectou");
        return;
    }
    const std::string ipA = "127.10.0." + std::to_string(ga.get_status().localSlot);
    (void)ipA;
    // B puxa muitos dados enquanto A troca pacotes UDP do jogo
    std::thread grande([&] { eco_tcp("127.10.0.1", p.jogo, 3 * 1024 * 1024, 30000, nullptr); });
    Sleep(200);
    const uint64_t antesA = ga.get_status().droppedReplayPkts;
    eco_udp("127.10.0.1", p.jogo, 150, 200, 2000);
    grande.join();
    const uint64_t descartadosA = ga.get_status().droppedReplayPkts - antesA;
    SF_CHECK(descartadosA == 0, "bug09: amigo A não perde pacotes legítimos na janela anti-replay (" +
                                    std::to_string(descartadosA) + " descartados)");
    ga.stop();
    gb.stop();
    host.stop();
}

// Bug 10: o servidor Photon aceitava qualquer chave pública DH do cliente. Com 0, 1 ou p-1 o segredo compartilhado
// vira um valor conhecido (a "criptografia" fica com chave previsível), e um valor gigante faz o servidor gastar
// CPU reduzindo um número de dezenas de KB a cada pedido.
void bug10_chave_publica_dh_fraca(const fs::path&) {
    const auto& p = sf::photon::oakley_prime_768_be();
    std::vector<uint8_t> pMenos1 = p;
    pMenos1.back() -= 1;  // termina em 0xFF
    std::vector<uint8_t> gigante(60000, 0xAB);
    const std::vector<std::pair<const char*, std::vector<uint8_t>>> ruins = {
        {"zero", {0}}, {"um", {1}}, {"p-1", pMenos1}, {"p", p}, {"gigante", gigante}};
    for (const auto& [nome, chave] : ruins) {
        sf::photon::PhotonCryptoSession s;
        std::vector<uint8_t> pub;
        SF_CHECK(!s.init_from_client_public_key(chave, pub) && !s.is_ready(),
                 std::string("bug10: chave pública DH inválida recusada: ") + nome);
    }
    // Uma chave normal (g^x mod p) continua aceita
    sf::photon::PhotonCryptoSession cli, srv;
    std::vector<uint8_t> pubCli, pubSrv;
    cli.init_from_client_public_key({2}, pubCli);  // só para gerar g^x aleatório
    SF_CHECK(srv.init_from_client_public_key(pubCli, pubSrv) && srv.is_ready(), "bug10: chave normal aceita");
}

// Cliente Photon mínimo (cópia do MiniClient do teste do servidor embutido)
struct PhotonMini {
    SOCKET sock = INVALID_SOCKET;
    sockaddr_in dst{};
    uint16_t peerId = 0xFFFF;
    uint32_t seq    = 0;
    std::array<uint8_t, 32> aesKey{};
    bool encrypted = false;

    bool open(uint16_t port) {
        sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock == INVALID_SOCKET) return false;
        DWORD timeoutMs = 1200;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
        dst.sin_family = AF_INET;
        dst.sin_port   = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
        return true;
    }
    void close() { if (sock != INVALID_SOCKET) { closesocket(sock); sock = INVALID_SOCKET; } }

    void send_cmd(uint8_t cmdType, uint8_t chan, const std::vector<uint8_t>& body, uint32_t totalCmdLen = 0) {
        const uint32_t clen = totalCmdLen ? totalCmdLen : static_cast<uint32_t>(12 + body.size());
        std::vector<uint8_t> pkt(12 + clen, 0);
        pkt[0] = static_cast<uint8_t>(peerId >> 8); pkt[1] = static_cast<uint8_t>(peerId & 0xFF);
        pkt[3] = 1;
        pkt[12] = cmdType; pkt[13] = chan; pkt[14] = 1;
        pkt[16] = static_cast<uint8_t>(clen >> 24); pkt[17] = static_cast<uint8_t>(clen >> 16);
        pkt[18] = static_cast<uint8_t>(clen >> 8);  pkt[19] = static_cast<uint8_t>(clen & 0xFF);
        const uint32_t s = ++seq;
        pkt[20] = static_cast<uint8_t>(s >> 24); pkt[21] = static_cast<uint8_t>(s >> 16);
        pkt[22] = static_cast<uint8_t>(s >> 8);  pkt[23] = static_cast<uint8_t>(s & 0xFF);
        if (!body.empty()) std::memcpy(pkt.data() + 24, body.data(), body.size());
        sendto(sock, reinterpret_cast<const char*>(pkt.data()), static_cast<int>(pkt.size()), 0,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
    }

    // Espera o próximo payload de comando ENet que não seja ACK (ou CT_VERIFYCONNECT)
    bool recv_next(uint8_t& outCmdType, std::vector<uint8_t>& outPayload) {
        uint8_t rx[4096]{};
        for (int tries = 0; tries < 10; ++tries) {
            const int n = recvfrom(sock, reinterpret_cast<char*>(rx), sizeof(rx), 0, nullptr, nullptr);
            if (n < 24) return false;
            const uint8_t ct = rx[12];
            const uint32_t clen = (uint32_t(rx[16])<<24)|(uint32_t(rx[17])<<16)|(uint32_t(rx[18])<<8)|rx[19];
            if (ct == 1) continue;  // pula CT_ACK
            outCmdType = ct;
            if (clen >= 12 && static_cast<int>(12 + clen) <= n) {
                outPayload.assign(rx + 24, rx + 12 + clen);
            } else {
                outPayload.clear();
            }
            return true;
        }
        return false;
    }

    bool connect_and_init() {
        std::vector<uint8_t> connectBody(32, 0);
        send_cmd(2, 255, connectBody, 44);
        uint8_t ct = 0; std::vector<uint8_t> p;
        if (!recv_next(ct, p) || ct != 3 || p.size() < 2) return false;
        peerId = static_cast<uint16_t>((p[0] << 8) | p[1]);
        // Envia Init (V18, appId="peak-test")
        std::vector<uint8_t> init(41, 0);
        init[0] = 0xF3; init[1] = 0x00; init[2] = 1; init[3] = 8;
        std::memcpy(init.data() + 9, "peak-test", 9);
        send_cmd(6, 0, init);
        if (!recv_next(ct, p) || ct != 6 || p.size() < 3 || p[0] != 0xF3 || p[1] != 0x01) return false;
        return true;
    }

    bool send_op(uint8_t msgType, const sf::photon::OperationRequest& req, bool enc = false) {
        auto body = sf::photon::serialize_operation_request(sf::photon::ProtocolVersion::V18, req);
        uint8_t mt = msgType;
        if (enc && encrypted) {
            std::vector<uint8_t> c;
            if (!sf::photon::aes256_cbc_encrypt(aesKey, body.data(), body.size(), c)) return false;
            body = std::move(c);
            mt |= 0x80;
        }
        std::vector<uint8_t> msg(2 + body.size());
        msg[0] = 0xF3; msg[1] = mt;
        std::memcpy(msg.data() + 2, body.data(), body.size());
        send_cmd(6, 0, msg);
        return true;
    }

    bool recv_op_response(sf::photon::OperationResponse& resp) {
        uint8_t ct = 0; std::vector<uint8_t> p;
        for (int i = 0; i < 6; ++i) {
            if (!recv_next(ct, p)) return false;
            if (ct != 6 || p.size() < 3 || p[0] != 0xF3) continue;
            const bool isEnc = (p[1] & 0x80) != 0;
            const uint8_t mt = p[1] & 0x7F;
            if (mt != 3 && mt != 7) continue;
            const uint8_t* ptr = p.data() + 2;
            size_t len = p.size() - 2;
            std::vector<uint8_t> dec;
            if (isEnc && encrypted) {
                if (!sf::photon::aes256_cbc_decrypt(aesKey, ptr, len, dec)) return false;
                ptr = dec.data(); len = dec.size();
            }
            return sf::photon::deserialize_operation_response(sf::photon::ProtocolVersion::V18, ptr, len, resp);
        }
        return false;
    }

    bool recv_event(sf::photon::EventData& ev) {
        uint8_t ct = 0; std::vector<uint8_t> p;
        for (int i = 0; i < 8; ++i) {
            if (!recv_next(ct, p)) return false;
            if (ct != 6 || p.size() < 3 || p[0] != 0xF3 || (p[1] & 0x7F) != 4) continue;
            return sf::photon::deserialize_event_data(sf::photon::ProtocolVersion::V18, p.data() + 2, p.size() - 2, ev);
        }
        return false;
    }
};

// Conecta, autentica e entra na sala; devolve o número do ator (0 se falhou)
int32_t photon_entrar(PhotonMini& c, uint16_t porta, const std::string& uid, const std::string& sala) {
    if (!c.open(porta) || !c.connect_and_init()) return 0;
    sf::photon::OperationRequest a;
    a.opCode    = 230;
    a.params[224] = sf::photon::PhotonValue::make_string("peak-test");
    a.params[220] = sf::photon::PhotonValue::make_string("3.1");
    a.params[225] = sf::photon::PhotonValue::make_string(uid);
    c.send_op(2, a);
    sf::photon::OperationResponse r;
    if (!c.recv_op_response(r) || r.returnCode != 0) return 0;
    sf::photon::OperationRequest jg;
    jg.opCode     = 226;
    jg.params[255] = sf::photon::PhotonValue::make_string(sala);
    jg.params[215] = sf::photon::PhotonValue::make_byte(1);  // JoinOrCreate
    c.send_op(2, jg);
    if (!c.recv_op_response(r) || r.returnCode != 0) return 0;
    return r.params[254].as_int();
}

// Bug 11: o mesmo cliente pedindo para entrar de novo na MESMA sala (reenvio do jogo depois de um atraso) ganhava um
// segundo ator; o primeiro ficava fantasma na lista, recebendo eventos e às vezes preso como MasterClient.
void bug11_entrar_duas_vezes_cria_fantasma(const fs::path&) {
    sf::photon::PhotonLocalServer srv;
    sf::photon::PhotonServerConfig pc;
    pc.nameServerPort   = 48458;
    pc.masterServerPort = 48455;
    pc.gameServerPort   = 48456;
    pc.enableTcp        = false;
    std::string err;
    if (!srv.start(pc, &err)) {
        SF_CHECK(false, "bug11: servidor Photon abriu: " + err);
        return;
    }
    PhotonMini c;
    const int32_t a1 = photon_entrar(c, 48456, "76561197960200001", "SALA_B11");
    sf::photon::OperationRequest jg;
    jg.opCode     = 226;
    jg.params[255] = sf::photon::PhotonValue::make_string("SALA_B11");
    c.send_op(2, jg);
    sf::photon::OperationResponse r;
    bool ok = false;
    for (int i = 0; i < 4 && !ok; ++i) ok = c.recv_op_response(r) && r.opCode == 226;
    SF_CHECK(a1 == 1 && ok && r.returnCode == 0, "bug11: segundo pedido de entrada respondido");
    const auto lista = r.params[252].i32Arr;
    SF_CHECK(r.params[254].as_int() == a1 && lista.size() == 1,
             "bug11: repetir a entrada mantém o mesmo ator, sem fantasma (ator " + std::to_string(r.params[254].as_int()) +
                 ", " + std::to_string(lista.size()) + " na sala)");
    c.close();
    srv.stop();
}

// Bug 12: qualquer cliente podia trocar o MasterClient da sala para um número de ator que não existe (ou que já
// saiu). A sala ficava sem dono: ninguém mais rodava a lógica de MasterClient (inimigos, fim de fase, etc.).
void bug12_master_client_inexistente(const fs::path&) {
    sf::photon::PhotonLocalServer srv;
    sf::photon::PhotonServerConfig pc;
    pc.nameServerPort   = 48468;
    pc.masterServerPort = 48465;
    pc.gameServerPort   = 48466;
    pc.enableTcp        = false;
    std::string err;
    if (!srv.start(pc, &err)) {
        SF_CHECK(false, "bug12: servidor Photon abriu: " + err);
        return;
    }
    PhotonMini c;
    const int32_t a1 = photon_entrar(c, 48466, "76561197960200002", "SALA_B12");
    sf::photon::OperationRequest sp;
    sp.opCode = 252;
    sf::photon::PhotonValue props = sf::photon::PhotonValue::make_hashtable();
    props.entries.emplace_back(sf::photon::PhotonValue::make_byte(248), sf::photon::PhotonValue::make_i32(99));
    sp.params[251] = props;
    c.send_op(2, sp);
    sf::photon::OperationResponse r;
    for (int i = 0; i < 4; ++i) {
        if (c.recv_op_response(r) && r.opCode == 252) break;
    }
    sf::photon::OperationRequest gp;
    gp.opCode = 251;
    c.send_op(2, gp);
    int32_t master = -1;
    for (int i = 0; i < 4; ++i) {
        if (!c.recv_op_response(r) || r.opCode != 251) continue;
        for (const auto& [k, v] : r.params[248].entries) {
            if (k.as_int(-1) == 248) master = v.as_int(-1);
        }
        break;
    }
    SF_CHECK(a1 == 1 && master == 1,
             "bug12: MasterClient não muda para um ator que não existe (ficou " + std::to_string(master) + ")");
    c.close();
    srv.stop();
}

// Bug 13: chaves numéricas de tipos diferentes eram comparadas truncando para 32 bits: a chave Int64 2^32+1 era
// tratada como a chave Int32 1 e sobrescrevia a propriedade errada da sala/jogador.
void bug13_chave_int64_truncada(const fs::path&) {
    using sf::photon::PhotonValue;
    PhotonValue ht = PhotonValue::make_hashtable();
    sf::photon::hashtable_set(ht, PhotonValue::make_i32(1), PhotonValue::make_string("um"));
    PhotonValue grande;
    grande.kind   = sf::photon::ValueKind::Int64;
    grande.i64Val = (int64_t(1) << 32) + 1;
    sf::photon::hashtable_set(ht, grande, PhotonValue::make_string("grande"));
    const PhotonValue* v = sf::photon::hashtable_find(ht, PhotonValue::make_i32(1));
    SF_CHECK(ht.entries.size() == 2 && v && v->as_string() == "um",
             "bug13: chave Int64 2^32+1 não se confunde com a chave Int32 1");
    PhotonValue cinco;
    cinco.kind   = sf::photon::ValueKind::Int64;
    cinco.i64Val = 5;
    SF_CHECK(cinco.equals_key(PhotonValue::make_byte(5)), "bug13: Int64 5 continua igual a Byte 5");
}

// Bug 14: no protocolo 16 um array de arrays ('y' com elementos 'y', ex. int[][]) era reenviado como object[] ('z'):
// o jogo do outro lado recebia um tipo diferente do que mandou e quebrava ao converter (InvalidCastException).
void bug14_array_aninhado_muda_de_tipo(const fs::path&) {
    // evento 7, 1 parâmetro: chave 9 -> 'y' 2 elementos do tipo 'y' (int[] {5} e int[] {7})
    const std::vector<uint8_t> ev = {0x07, 0x00, 0x01, 0x09, 0x79, 0x00, 0x02, 0x79,
                                     0x00, 0x01, 0x69, 0x00, 0x00, 0x00, 0x05,
                                     0x00, 0x01, 0x69, 0x00, 0x00, 0x00, 0x07};
    sf::photon::EventData e;
    const bool leu = sf::photon::deserialize_event_data(sf::photon::ProtocolVersion::V16, ev.data(), ev.size(), e);
    const auto volta = sf::photon::serialize_event_data(sf::photon::ProtocolVersion::V16, e);
    SF_CHECK(leu && volta == ev, "bug14: int[][] do protocolo 16 é reenviado byte a byte igual (sem virar object[])");
}

// Bug 15: RemoveFromRoomCache (cache=6) ignorava o filtro de dados. No PUN2, destruir UM objeto manda "remover o
// evento 202 com instantiationId X"; o servidor apagava TODAS as criações em cache e quem entrava depois não via
// nenhum objeto da sala.
void bug15_remover_do_cache_ignora_filtro(const fs::path&) {
    using sf::photon::PhotonValue;
    sf::photon::PhotonLocalServer srv;
    sf::photon::PhotonServerConfig pc;
    pc.nameServerPort   = 48478;
    pc.masterServerPort = 48475;
    pc.gameServerPort   = 48476;
    pc.enableTcp        = false;
    std::string err;
    if (!srv.start(pc, &err)) {
        SF_CHECK(false, "bug15: servidor Photon abriu: " + err);
        return;
    }
    auto filtro = [](int32_t id) {
        PhotonValue h = PhotonValue::make_hashtable();
        h.entries.emplace_back(PhotonValue::make_byte(0), PhotonValue::make_i32(id));
        return h;
    };
    PhotonMini c1, c2;
    photon_entrar(c1, 48476, "76561197960200003", "SALA_B15");
    for (int32_t id : {1001, 1002, 1003}) {
        sf::photon::OperationRequest re;
        re.opCode     = 253;
        re.params[244] = PhotonValue::make_byte(202);
        re.params[247] = PhotonValue::make_byte(4);
        re.params[245] = filtro(id);
        c1.send_op(2, re);
    }
    sf::photon::OperationRequest rm;
    rm.opCode     = 253;
    rm.params[244] = PhotonValue::make_byte(202);
    rm.params[247] = PhotonValue::make_byte(6);
    rm.params[245] = filtro(1002);
    c1.send_op(2, rm);
    Sleep(300);
    photon_entrar(c2, 48476, "76561197960200004", "SALA_B15");
    std::set<int32_t> recebidos;
    sf::photon::EventData ev;
    while (c2.recv_event(ev)) {
        if (ev.code != 202) continue;
        for (const auto& [k, v] : ev.params[245].entries) recebidos.insert(v.as_int());
    }
    SF_CHECK(recebidos == std::set<int32_t>({1001, 1003}),
             "bug15: remover do cache só o objeto 1002 mantém os outros (" + std::to_string(recebidos.size()) +
                 " recebidos)");
    c1.close();
    c2.close();
    srv.stop();
}

// Bug 16: a leitura TCP do Photon apagava cada quadro do começo do buffer (memmove do resto a cada quadro) e mandava
// um send() por resposta: uma rajada de quadros pequenos custava tempo quadrático e travava o servidor.
void bug16_tcp_photon_quadratico(const fs::path&) {
    sf::photon::PhotonLocalServer srv;
    sf::photon::PhotonServerConfig pc;
    pc.nameServerPort   = 48488;
    pc.masterServerPort = 48485;
    pc.gameServerPort   = 48486;
    pc.enableTcp        = true;
    pc.tcpNamePort      = 48493;
    pc.tcpMasterPort    = 48490;
    pc.tcpGamePort      = 48491;
    std::string err;
    if (!srv.start(pc, &err)) {
        SF_CHECK(false, "bug16: servidor Photon abriu: " + err);
        return;
    }
    SOCKET c = conectar_tcp("127.0.0.1", 48493, 3000);
    if (c == INVALID_SOCKET) {
        SF_CHECK(false, "bug16: conectou no TCP do Photon");
        srv.stop();
        return;
    }
    constexpr int kPings = 200000;
    std::vector<uint8_t> rajada(static_cast<size_t>(kPings) * 5);
    for (int i = 0; i < kPings; ++i) rajada[static_cast<size_t>(i) * 5] = 0xF0;
    std::atomic<size_t> recebido{0};
    std::thread leitor([&] {
        char b[65536];
        while (recebido.load() < static_cast<size_t>(kPings) * 9) {
            const int n = recv(c, b, sizeof(b), 0);
            if (n <= 0) break;
            recebido += static_cast<size_t>(n);
        }
    });
    const uint64_t t0 = GetTickCount64();
    size_t off = 0;
    while (off < rajada.size()) {
        const int n = send(c, reinterpret_cast<const char*>(rajada.data() + off), static_cast<int>(rajada.size() - off), 0);
        if (n <= 0) break;
        off += static_cast<size_t>(n);
    }
    leitor.join();
    const uint64_t ms = GetTickCount64() - t0;
    std::cout << "  [bug16] " << kPings << " pings em " << ms << " ms\n";
    SF_CHECK(recebido.load() == static_cast<size_t>(kPings) * 9 && ms < 500,
             "bug16: 200 mil pings TCP respondidos em menos de 0,5 s (" + std::to_string(ms) + " ms)");
    closesocket(c);
    srv.stop();
}

// Bug 17: o servidor Photon desistia de um comando confiável depois de 12 reenvios (~2,6 s) e só jogava fora. Um
// cliente que perdeu os ACKs nesse intervalo (oscilação do Wi-Fi) ficava esperando aquela sequência para sempre:
// o jogo dele congelava sem nunca cair. Agora o reenvio continua (com intervalo crescente) até o par ser desligado.
void bug17_photon_desiste_do_reenvio_cedo(const fs::path&) {
    sf::photon::PhotonLocalServer srv;
    sf::photon::PhotonServerConfig pc;
    pc.nameServerPort   = 48498;
    pc.masterServerPort = 48495;
    pc.gameServerPort   = 48496;
    pc.enableTcp        = false;
    std::string err;
    if (!srv.start(pc, &err)) {
        SF_CHECK(false, "bug17: servidor Photon abriu: " + err);
        return;
    }
    PhotonMini c;  // nunca manda ACK: tudo o que o servidor manda de confiável fica para reenviar
    photon_entrar(c, 48496, "76561197960200005", "SALA_B17");
    DWORD curto = 200;
    setsockopt(c.sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&curto), sizeof(curto));
    const uint64_t t0 = GetTickCount64();
    bool chegouDepois = false;
    uint8_t rx[4096];
    while (GetTickCount64() - t0 < 6000) {
        const int n = recvfrom(c.sock, reinterpret_cast<char*>(rx), sizeof(rx), 0, nullptr, nullptr);
        if (n >= 24 && rx[12] != 1 && GetTickCount64() - t0 > 4000) chegouDepois = true;
    }
    SF_CHECK(chegouDepois, "bug17: comando confiável sem ACK continua sendo reenviado depois de 4 s");
    c.close();
    srv.stop();
}

// Bug 18: se a leitura da lista de controles voltasse vazia por um instante (lista mudando no meio da consulta, ou
// consulta de propriedades do HID falhando durante a reconexão), as listas de bloqueio de TODOS os jogadores eram
// zeradas: cada jogador passava a controlar todos os personagens até o próximo plugue.
void bug18_lista_vazia_zera_isolamento_de_controles(const fs::path&) {
    auto pad = [](const wchar_t* path, uint16_t pid) {
        sf::HidGamepadInfo g;
        g.devicePath = path;
        g.vid        = 0x045E;
        g.pid        = pid;
        return g;
    };
    const auto a = pad(L"\\\\?\\hid#vid_045e&pid_0b12#a", 0x0B12);
    const auto b = pad(L"\\\\?\\hid#vid_045e&pid_0b13#b", 0x0B13);
    auto cfgA = std::make_unique<sf::HookConfig>();
    auto cfgB = std::make_unique<sf::HookConfig>();
    std::vector<sf::ActiveInstance> insts(2);
    insts[0].slot.xinputSlot = 0;
    insts[0].allowedHidLower = a.devicePath;
    insts[0].allowedVid      = a.vid;
    insts[0].allowedPid      = a.pid;
    insts[0].sharedCfg       = cfgA.get();
    insts[1].slot.xinputSlot = 1;
    insts[1].allowedHidLower = b.devicePath;
    insts[1].allowedVid      = b.vid;
    insts[1].allowedPid      = b.pid;
    insts[1].sharedCfg       = cfgB.get();
    sf::SessionManager sm;
    sm.test_set_instances(std::move(insts));
    sm.test_apply_hid_list({a, b});
    auto bloqueia = [](const sf::HookConfig& c, const std::wstring& path) {
        for (uint32_t i = 0; i < c.blockedHidCount; ++i) {
            if (path == c.blockedHidPaths[i]) return true;
        }
        return false;
    };
    SF_CHECK(bloqueia(*cfgA, b.devicePath) && bloqueia(*cfgB, a.devicePath), "bug18: cada jogador bloqueia o controle do outro");
    sm.test_apply_hid_list({});  // leitura falhou por um instante
    SF_CHECK(bloqueia(*cfgA, b.devicePath) && bloqueia(*cfgB, a.devicePath),
             "bug18: leitura vazia da lista de controles não zera o isolamento dos jogadores");
    sm.test_set_instances({});
}

// Bug 19: a cópia para o RetroBat só comparava o TAMANHO. Um perfil editado com o mesmo número de bytes ("1920" ->
// "2560", porta 47584 -> 47585) ou uma versão nova do SplitForge.exe com o mesmo tamanho nunca chegava ao RetroBat.
void bug19_retrobat_compara_so_tamanho(const fs::path& root) {
    std::error_code ec;
    const fs::path rb  = root / L"bug19_rb";
    const fs::path bin = root / L"bug19_bin";
    fs::remove_all(rb, ec);
    fs::remove_all(bin, ec);
    fs::create_directories(rb / L"emulationstation" / L".emulationstation", ec);
    fs::create_directories(bin / L"profiles", ec);
    const std::string v1 = std::string("{\"width\": 1920, \"pad\": \"") + std::string(80, 'x') + "\"}";
    std::string v2 = v1;
    v2.replace(v2.find("1920"), 4, "2560");
    { std::ofstream(bin / L"profiles" / L"jogo.json", std::ios::binary) << v1; }
    sf::AppSettings st;
    sf::RetroBatSync::install_integration(rb, bin, st, false);
    Sleep(50);
    { std::ofstream(bin / L"profiles" / L"jogo.json", std::ios::binary) << v2; }
    sf::RetroBatSync::install_integration(rb, bin, st, false);
    std::ifstream in(rb / L"emulators" / L"splitforge" / L"profiles" / L"jogo.json", std::ios::binary);
    const std::string copiado((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    SF_CHECK(copiado == v2, "bug19: perfil editado com o mesmo tamanho chega ao RetroBat");
    in.close();
    fs::remove_all(rb, ec);
    fs::remove_all(bin, ec);
}

// Bug 20: um argumento do perfil que vira texto vazio (ex. "{HOST_IP}" sem anfitrião) sumia da linha de comando, e
// todos os argumentos seguintes andavam uma posição: "-connect" "" "-port" "7777" virava "-connect -port 7777".
void bug20_argumento_vazio_some(const fs::path&) {
    const std::wstring linha = L"jogo.exe -connect " + sf::quote_arg(L"") + L" -port 7777";
    int n = 0;
    LPWSTR* argv = CommandLineToArgvW(linha.c_str(), &n);
    const bool ok = argv && n == 5 && std::wstring(argv[2]).empty() && std::wstring(argv[3]) == L"-port";
    if (argv) LocalFree(argv);
    SF_CHECK(ok, "bug20: argumento vazio continua na posição dele (" + std::to_string(n) + " argumentos)");
}

// Bug 21: steam_appid.txt salvo pelo Bloco de Notas com BOM (UTF-8 ou UTF-16) era ignorado (stoul falhava) e "-1"
// virava o appid 4294967295 (o stoul aceita sinal e dá a volta). O jogo ficava sem appid ou com um appid absurdo.
void bug21_steam_appid_com_bom_ou_negativo(const fs::path& root) {
    std::error_code ec;
    auto testa = [&](const char* nome, const std::string& bytes) -> uint32_t {
        const fs::path d = root / (std::wstring(L"bug21_") + sf::utf8_to_wide(nome));
        fs::remove_all(d, ec);
        fs::create_directories(d, ec);
        { std::ofstream(d / L"steam_appid.txt", std::ios::binary) << bytes; }
        const uint32_t v = sf::detect_steam_appid_from_folder(d, {});
        fs::remove_all(d, ec);
        return v;
    };
    SF_CHECK(testa("bom8", "\xEF\xBB\xBF" "1966720") == 1966720u, "bug21: steam_appid.txt UTF-8 com BOM é lido");
    SF_CHECK(testa("utf16", std::string("\xFF\xFE" "1\0" "9\0" "6\0" "6\0" "7\0" "2\0" "0\0", 16)) == 1966720u,
             "bug21: steam_appid.txt UTF-16 é lido");
    SF_CHECK(testa("neg", "-1") == 0u, "bug21: steam_appid.txt com -1 não vira um appid absurdo");
    SF_CHECK(testa("ok", "1966720\r\n") == 1966720u, "bug21: steam_appid.txt normal continua lido");
}

// Bug 22: o leitor de VDF (a) apagava a barra de escapes que não conhece: "D:\\SteamLibrary" escrito sem escapar
// (ferramentas de terceiros, Steam antiga) virava "D:SteamLibrary" e a biblioteca sumia; (b) não tinha limite de
// profundidade: um arquivo corrompido com muitos '{' estourava a pilha e fechava o SplitForge na abertura.
void bug22_vdf_escape_e_profundidade(const fs::path&) {
    sf::VdfNode raiz;
    const bool leu = sf::parse_vdf("\"libraryfolders\" { \"0\" { \"path\" \"D:\\SteamLibrary\" } }", raiz);
    const sf::VdfNode* lf = raiz.find_child_ci("libraryfolders");
    const sf::VdfNode* z  = lf ? lf->find_child_ci("0") : nullptr;
    const auto path       = z ? z->find_value_ci("path") : std::nullopt;
    SF_CHECK(leu && path && *path == "D:\\SteamLibrary",
             "bug22: barra sem escape no caminho é mantida (" + (path ? *path : std::string("?")) + ")");
    const auto escapado = [] {
        sf::VdfNode r;
        sf::parse_vdf("\"a\" \"C:\\\\Jogos\\\"x\\\"\"", r);
        auto v = r.find_value_ci("a");
        return v ? *v : std::string();
    }();
    SF_CHECK(escapado == "C:\\Jogos\"x\"", "bug22: escapes conhecidos (\\\\ e \\\") continuam funcionando: " + escapado);
    std::string fundo;
    for (int i = 0; i < 200000; ++i) fundo += "\"k\" { ";
    std::string err;
    sf::VdfNode r2;
    const bool aceitou = sf::parse_vdf(fundo, r2, &err);  // antes: estouro de pilha (o teste nem terminava)
    SF_CHECK(!aceitou && !err.empty(), "bug22: VDF aninhado demais é recusado sem derrubar o programa");
}

// Bug 23: um perfil de jogo com UM campo de tipo errado (ex. "launch_delay_ms": "500" escrito à mão, ou um número
// dentro de launch_args) era descartado inteiro; e "listen_port_base": 70000 virava a porta 4464 sem aviso.
void bug23_perfil_com_campo_de_tipo_errado(const fs::path& root) {
    const fs::path f = root / L"bug23_perfil.json";
    {
        std::ofstream o(f, std::ios::binary);
        o << R"({"id":"jogo_x","name":"Jogo X","executable_name":"x.exe","launch_delay_ms":"500",)"
             R"("launch_args":["-windowed", 2, "-nosplash"],"hooks":{"strip_borders":"sim","window_guardian":false},)"
             R"("steam_emu":{"enabled":true,"listen_port_base":70000}})";
    }
    sf::GameProfile p;
    std::string err;
    const bool ok = sf::ProfileManager::load_profile_file(f, p, &err);
    SF_CHECK(ok && p.id == "jogo_x" && p.executableName == "x.exe",
             "bug23: perfil com um campo de tipo errado ainda é carregado (" + err + ")");
    SF_CHECK(ok && !p.hooks.windowGuardian && p.steamEmu.enabled, "bug23: os campos certos do perfil são mantidos");
    SF_CHECK(ok && p.launchArgs.size() == 2 && p.launchArgs[1] == "-nosplash",
             "bug23: argumentos de texto mantidos, item de tipo errado ignorado");
    SF_CHECK(ok && p.steamEmu.listenPortBase == 47584,
             "bug23: porta fora do intervalo volta ao padrão (" + std::to_string(p.steamEmu.listenPortBase) + ")");
}

// Bug 24: o RetroBat guarda tempo de jogo, vezes jogadas e favorito no gamelist.xml. Na sincronização seguinte o
// SplitForge mantinha esses dados procurando pelo caminho do jogo, mas lia o caminho ESCAPADO do XML
// ("Tom &amp; Jerry") e procurava o nome real ("Tom & Jerry"): jogos com & ou ' perdiam o histórico a cada sync.
void bug24_historico_retrobat_com_e_comercial(const fs::path& root) {
    std::error_code ec;
    const fs::path rb = root / L"bug24_rb";
    fs::remove_all(rb, ec);
    fs::create_directories(rb / L"emulationstation" / L".emulationstation", ec);
    const fs::path exe = root / L"bug24_jogo" / L"jogo.exe";
    fs::create_directories(exe.parent_path(), ec);
    write_minimal_pe_exe(exe, true, 16384);
    sf::GameEntry g{};
    g.id             = "custom_tj";
    g.name           = "Tom & Jerry's Party";
    g.installDir     = exe.parent_path();
    g.executablePath = exe;
    g.arch           = sf::PeArch::X64;
    const auto r1 = sf::RetroBatSync::sync_games_to_drive(rb, {g}, {}, false);
    // O usuário joga: o RetroBat grava o histórico no gamelist
    std::string xml;
    {
        std::ifstream in(r1.gamelistPath, std::ios::binary);
        xml.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    const size_t fim = xml.find("</game>");
    if (!r1.ok || fim == std::string::npos) {
        SF_CHECK(false, "bug24: primeira sincronização gerou o gamelist");
        return;
    }
    xml.insert(fim, "<playcount>7</playcount><favorite>true</favorite>");
    { std::ofstream(r1.gamelistPath, std::ios::binary | std::ios::trunc) << xml; }
    g.name = "Tom & Jerry's Party";  // mesma lista, sincroniza de novo (ex. jogo novo instalado)
    sf::GameEntry outro = g;
    outro.id   = "custom_outro";
    outro.name = "Outro Jogo";
    const auto r2 = sf::RetroBatSync::sync_games_to_drive(rb, {g, outro}, {}, false);
    std::ifstream in2(r2.gamelistPath, std::ios::binary);
    const std::string xml2((std::istreambuf_iterator<char>(in2)), std::istreambuf_iterator<char>());
    SF_CHECK(xml2.find("<playcount>7</playcount>") != std::string::npos &&
                 xml2.find("<favorite>true</favorite>") != std::string::npos,
             "bug24: histórico do jogo com & e ' sobrevive à sincronização seguinte");
    in2.close();
    fs::remove_all(rb, ec);
}

// Bug 25: dois jogos com o mesmo nome (duas cópias, versões diferentes) ganhavam o arquivo "Nome.splitforge" na ordem
// em que a lista vinha; se a ordem mudava entre uma sincronização e outra, os arquivos trocavam de jogo e o histórico,
// favorito e capa de um iam parar no outro.
void bug25_nomes_iguais_trocam_de_arquivo(const fs::path& root) {
    std::error_code ec;
    const fs::path rb = root / L"bug25_rb";
    fs::remove_all(rb, ec);
    fs::create_directories(rb / L"emulationstation" / L".emulationstation", ec);
    auto jogo = [&](const char* id) {
        const fs::path exe = root / (L"bug25_" + sf::utf8_to_wide(id)) / L"clone.exe";
        fs::create_directories(exe.parent_path(), ec);
        write_minimal_pe_exe(exe, true, 16384);
        sf::GameEntry g{};
        g.id             = id;
        g.name           = "Clone";
        g.installDir     = exe.parent_path();
        g.executablePath = exe;
        g.arch           = sf::PeArch::X64;
        return g;
    };
    const auto a = jogo("custom_a"), b = jogo("custom_b");
    auto dono = [&](const std::vector<sf::GameEntry>& lista) {
        const auto r = sf::RetroBatSync::sync_games_to_drive(rb, lista, {}, false);
        std::ifstream in(r.romsDir / L"Clone.splitforge", std::ios::binary);
        const std::string c((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        return c.find("custom_a") != std::string::npos ? std::string("a") : std::string("b");
    };
    const std::string d1 = dono({b, a});
    const std::string d2 = dono({a, b});
    SF_CHECK(d1 == d2, "bug25: o arquivo Clone.splitforge continua com o mesmo jogo quando a ordem da lista muda");
    fs::remove_all(rb, ec);
}

// BMP 24 bits simples (o WIC lê sem precisar de codificador)
void escrever_bmp(const fs::path& f, int w, int h, uint8_t tom) {
    const int linha = ((w * 3 + 3) / 4) * 4;
    const uint32_t dados = static_cast<uint32_t>(linha * h);
    std::vector<uint8_t> b(54 + dados, tom);
    auto w32 = [&](size_t o, uint32_t v) { std::memcpy(b.data() + o, &v, 4); };
    auto w16 = [&](size_t o, uint16_t v) { std::memcpy(b.data() + o, &v, 2); };
    b[0] = 'B';
    b[1] = 'M';
    w32(2, 54 + dados);
    w32(6, 0);
    w32(10, 54);
    w32(14, 40);
    w32(18, static_cast<uint32_t>(w));
    w32(22, static_cast<uint32_t>(h));
    w16(26, 1);
    w16(28, 24);
    w32(30, 0);
    w32(34, dados);
    w32(38, 2835);
    w32(42, 2835);
    w32(46, 0);
    w32(50, 0);
    std::ofstream(f, std::ios::binary).write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

// Bug 26: o limite de VRAM (e o "liberar ao minimizar") soltava a textura NA HORA, no meio do quadro. O ImGui já tinha
// guardado o ponteiro dela na lista de desenho do quadro atual: ao rolar uma biblioteca grande, o desenho usava uma
// textura já destruída (uso de memória liberada: tela piscando, erro do D3D ou fechamento do app).
void bug26_textura_liberada_no_meio_do_quadro(const fs::path& root) {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr,
                                 &ctx))) {
        std::cout << "  [bug26] sem D3D11 WARP, teste pulado\n";
        return;
    }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::error_code ec;
    const fs::path dir = root / L"bug26_capas";
    fs::create_directories(dir, ec);
    std::vector<fs::path> capas;
    for (int i = 0; i < 9; ++i) {
        capas.push_back(dir / (L"capa" + std::to_wstring(i) + L".bmp"));
        escrever_bmp(capas.back(), 512, 512, static_cast<uint8_t>(20 * i));
    }
    {
        sf::TextureManager tm;
        tm.init(dev);
        const sf::LoadedTexture primeira = tm.get_or_load_image(capas[0]);
        if (!primeira.valid()) {
            SF_CHECK(false, "bug26: capa carregada pelo WIC");
        } else {
            primeira.srv->AddRef();  // a "lista de desenho" deste quadro ainda aponta para ela
            for (size_t i = 1; i < capas.size(); ++i) tm.get_or_load_image(capas[i]);  // passa do limite: descarta a 1ª
            const ULONG refs = primeira.srv->AddRef();
            primeira.srv->Release();
            // refs == 3: o gerenciador ainda segura a textura até o fim do quadro; refs == 2: já soltou
            SF_CHECK(refs >= 3, "bug26: textura descartada continua viva até o fim do quadro (refs " +
                                    std::to_string(refs) + ")");
            tm.shutdown();
            primeira.srv->Release();
        }
    }
    ctx->Release();
    dev->Release();
    fs::remove_all(dir, ec);
}

// Bug 27: o SplitForge registrava os controles com RIDEV_INPUTSINK (receber mesmo em segundo plano). Com os jogos
// rodando, cada leitura de cada controle (250 a 1000 por segundo) virava uma mensagem WM_INPUT que acordava o laço da
// interface: CPU gasta à toa durante toda a partida. O "Detectar controle" só é usado com o SplitForge em primeiro plano.
void bug27_controles_acordam_o_app_em_segundo_plano(const fs::path&) {
    HWND w = CreateWindowExW(0, L"STATIC", L"bug27", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!w) {
        SF_CHECK(false, "bug27: janela de mensagens criada");
        return;
    }
    sf::DeviceManager::register_host_raw_input(w);
    UINT n = 0;
    GetRegisteredRawInputDevices(nullptr, &n, sizeof(RAWINPUTDEVICE));
    std::vector<RAWINPUTDEVICE> regs(n);
    if (n) GetRegisteredRawInputDevices(regs.data(), &n, sizeof(RAWINPUTDEVICE));
    bool sink = false;
    for (const auto& r : regs) {
        if (r.usUsagePage == 0x01 && (r.usUsage == 0x04 || r.usUsage == 0x05) && (r.dwFlags & RIDEV_INPUTSINK)) sink = true;
    }
    SF_CHECK(!regs.empty() && !sink, "bug27: controles não acordam o SplitForge quando ele está em segundo plano");
    for (auto& r : regs) {
        r.dwFlags    = RIDEV_REMOVE;
        r.hwndTarget = nullptr;
    }
    if (!regs.empty()) RegisterRawInputDevices(regs.data(), static_cast<UINT>(regs.size()), sizeof(RAWINPUTDEVICE));
    DestroyWindow(w);
}

// Bug 28: o fechamento em duas etapas só esperava rede e sessão. Com a varredura da biblioteca, a sincronização do
// RetroBat, o preflight ou o download de capas ainda rodando, o laço saía na hora com a janela VISÍVEL e o shutdown()
// ficava esperando essas threads: a janela congelava ("Não está respondendo") ao clicar em fechar.
void bug28_fechar_nao_espera_tarefas_de_fundo(const fs::path&) {
    using sf::ui_logic::CloseState;
    CloseState base;
    SF_CHECK(sf::ui_logic::close_ready(base), "bug28: sem nada rodando o app fecha");
    auto com = [&](bool CloseState::*campo) {
        CloseState s = base;
        s.*campo = true;
        return sf::ui_logic::close_ready(s);
    };
    SF_CHECK(!com(&CloseState::startupScan), "bug28: espera a varredura da biblioteca terminar antes de fechar");
    SF_CHECK(!com(&CloseState::retrobatSync), "bug28: espera a sincronização do RetroBat terminar antes de fechar");
    SF_CHECK(!com(&CloseState::preflight), "bug28: espera o preflight terminar antes de fechar");
    SF_CHECK(!com(&CloseState::artFetch), "bug28: espera o download de capas terminar antes de fechar");
}

// Bug 29: a tela de Configurações chamava validate_coldclient_files a cada quadro: até 9 pastas conferidas, cabeçalho PE e
// tabela de exports da steamclient64.dll (vários MB) lidos do disco 60 vezes por segundo enquanto a tela estava aberta.
void bug29_config_le_dll_todo_quadro(const fs::path& root) {
    const fs::path d = root / L"bug29_vazio";
    const uint64_t antes = sf::SteamEmuManager::coldclient_scan_count();
    for (int quadro = 0; quadro < 60; ++quadro) {
        sf::SteamEmuManager::validate_coldclient_files_cached(d, d, 10000 + static_cast<uint64_t>(quadro) * 16);
    }
    const uint64_t varreduras = sf::SteamEmuManager::coldclient_scan_count() - antes;
    SF_CHECK(varreduras == 1, "bug29: 1 segundo de tela aberta faz 1 varredura no disco (fez " + std::to_string(varreduras) + ")");
    sf::SteamEmuManager::validate_coldclient_files_cached(d, d, 10000 + 5000);
    SF_CHECK(sf::SteamEmuManager::coldclient_scan_count() - antes == 2, "bug29: depois do prazo confere o disco de novo");
    sf::SteamEmuManager::validate_coldclient_files_cached(root / L"bug29_outro", d, 15001);
    SF_CHECK(sf::SteamEmuManager::coldclient_scan_count() - antes == 3, "bug29: pasta trocada confere na hora");
}

// Bug 30: a aba Logs copiava as até 2000 entradas (com 3 strings cada) a cada quadro, mesmo sem log novo, e ainda
// contava como "atividade ao vivo": o modo econômico nunca deixava a tela descansar com a aba aberta.
void bug30_aba_logs_copia_tudo_todo_quadro(const fs::path&) {
    auto& lg = sf::Logger::instance();
    lg.info("bug30", "linha");
    uint64_t rev = 0;
    std::vector<sf::LogEntry> v;
    SF_CHECK(lg.snapshot_if_changed(rev, v) && !v.empty(), "bug30: primeira leitura copia os logs");
    const bool copiou = lg.snapshot_if_changed(rev, v);
    SF_CHECK(!copiou, "bug30: sem log novo a aba não copia tudo de novo");
    lg.info("bug30", "outra");
    SF_CHECK(lg.snapshot_if_changed(rev, v) && v.back().message == "outra", "bug30: log novo aparece");
}

// Bug 31: um aviso (toast) de 4 s deixava a interface em taxa cheia (60+ quadros/s) os 4 s inteiros, mesmo parado
// no meio; só a entrada (~0,22 s) e a saída (~0,25 s) animam. No modo econômico isso é GPU gasta à toa a cada aviso.
void bug31_toast_mantem_taxa_cheia(const fs::path&) {
    using sf::ui_logic::toast_needs_full_rate;
    const uint64_t t0 = 100000, fim = t0 + 4000;
    SF_CHECK(toast_needs_full_rate(t0 + 50, t0, fim), "bug31: entrada do aviso anima em taxa cheia");
    SF_CHECK(!toast_needs_full_rate(t0 + 2000, t0, fim), "bug31: aviso parado no meio não força taxa cheia");
    SF_CHECK(toast_needs_full_rate(fim - 100, t0, fim), "bug31: saída do aviso anima em taxa cheia");
    SF_CHECK(!toast_needs_full_rate(fim + 1, t0, fim), "bug31: aviso que acabou não força quadros");
}

// Bug 32: a lista de nomes de mutex/evento que NÃO são isolados por jogador usava prefixos curtos como "wer", "wave",
// "epic", "eos", "ole", "perf", "shell", "intel" e "audio". O mutex de instância única de jogos como "WereworldMutex",
// "WavetaleSingleInstance" ou "EpicLootGame" ficava compartilhado e a segunda cópia do jogo se recusava a abrir.
void bug32_mutex_de_jogo_tratado_como_do_sistema(const fs::path&) {
    namespace hl = sf::hook::logic;
    const DWORD pid = 4242;
    for (const wchar_t* nome : {L"WereworldMutex", L"Local\\WavetaleSingleInstance", L"EpicLootGame", L"EosRacerLock",
                                L"OlympusRisingInstance", L"PerfectHeistMutex", L"ShellShockLive", L"IntelligenceGame",
                                L"AudiosurfRunning"}) {
        SF_CHECK(!hl::should_skip_isolated_name(nome, pid),
                 "bug32: mutex de jogo é isolado por jogador: " + sf::wide_to_utf8(nome));
    }
    for (const wchar_t* nome : {L"WERReportingForProcess1234", L"Local\\ole_channel", L"DirectSoundLock", L"dxgi_shared",
                                L"Global\\NVIDIA_xyz", L"SteamOverlay", L"AudioSrv_lock", L"EpicGamesLauncherMutex",
                                L"EOSOverlayIPC", L"OleDfRoot0001", L"PerfLibMutex", L"Wave_mapper"}) {
        SF_CHECK(hl::should_skip_isolated_name(nome, pid),
                 "bug32: nome do sistema/driver continua sem isolar: " + sf::wide_to_utf8(nome));
    }
}

// Bug 33: com dois controles do MESMO modelo (dois controles de Xbox iguais, mesmo VID/PID), o joystick WinMM dos dois
// jogadores era o primeiro joyID conectado com aquele VID/PID: os dois jogos liam o mesmo controle e o segundo
// controle não fazia nada nos jogos que usam WinMM (joyGetPosEx).
void bug33_dois_controles_iguais_mesmo_joystick(const fs::path&) {
    namespace hl = sf::hook::logic;
    const std::wstring a = L"\\\\?\\hid#vid_045e&pid_02ff&ig_00#7&aaa&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}";
    const std::wstring b = L"\\\\?\\hid#vid_045e&pid_02ff&ig_01#7&bbb&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}";
    const std::wstring outro = L"\\\\?\\hid#vid_054c&pid_09cc#7&ccc&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}";
    const int ordA = hl::same_model_hid_ordinal(a, {b, outro}, 0x045e, 0x02ff);
    const int ordB = hl::same_model_hid_ordinal(b, {a, outro}, 0x045e, 0x02ff);
    SF_CHECK(ordA != ordB, "bug33: dois controles iguais ficam com posições diferentes entre os do mesmo modelo");
    auto probe = [](UINT id, hl::JoyProbeResult& r) {
        r.capsOk    = true;
        r.vid       = id < 2 ? 0x045e : 0x054c;
        r.pid       = id < 2 ? 0x02ff : 0x09cc;
        r.connected = true;
    };
    const int joyA = hl::select_winmm_joy_id(3, 0x045e, 0x02ff, probe, ordA);
    const int joyB = hl::select_winmm_joy_id(3, 0x045e, 0x02ff, probe, ordB);
    SF_CHECK(joyA >= 0 && joyB >= 0 && joyA != joyB, "bug33: cada jogador lê um joystick WinMM diferente (" +
                                                       std::to_string(joyA) + " e " + std::to_string(joyB) + ")");
    SF_CHECK(hl::select_winmm_joy_id(3, 0x054c, 0x09cc, probe, 0) == 2, "bug33: controle de modelo único continua certo");
}

// Bug 34: se a leitura do retângulo ao vivo pegava o SplitForge no meio de uma gravação (seqlock ímpar nas 8
// tentativas), a DLL voltava ao retângulo do LANÇAMENTO: a janela do jogo pulava para o layout antigo por um instante
// (ex.: depois de trocar a divisão da tela). O certo é ficar com o último retângulo ao vivo lido.
void bug34_retangulo_volta_ao_do_lancamento(const fs::path&) {
    auto cfg = std::make_unique<sf::HookConfig>();
    const sf::SharedRect lancamento{0, 0, 1280, 720};
    const sf::SharedRect atual{1280, 0, 640, 1080};
    sf::write_live_target_rect(cfg.get(), atual);
    const sf::SharedRect r1 = sf::read_live_target_rect(cfg.get(), lancamento);
    SF_CHECK(r1.x == atual.x && r1.width == atual.width, "bug34: lê o retângulo ao vivo");
    InterlockedIncrement(&cfg->rectSeq);  // gravação em andamento
    const sf::SharedRect r2 = sf::read_live_target_rect(cfg.get(), lancamento);
    SF_CHECK(r2.x == atual.x && r2.width == atual.width,
             "bug34: no meio de uma gravação fica com o último retângulo ao vivo, não o do lançamento");
    InterlockedIncrement(&cfg->rectSeq);
}

// Bug 35: o SHGetFolderPath redirecionado cortava em MAX_PATH um caminho de jogador longo e devolvia S_OK (o jogo
// gravava numa pasta truncada). Na versão A, um caminho com letras fora da página de código virava "?" (pasta que
// não existe) ou, se a conversão falhava, o hook devolvia a pasta REAL: os saves dos jogadores se misturavam.
void bug35_pasta_redirecionada_truncada_ou_real(const fs::path&) {
    namespace hl = sf::hook::logic;
    const std::wstring longo = L"C:\\SplitForge\\" + std::wstring(280, L'x') + L"\\Documents";
    const std::wstring curto = L"C:\\SPLITF~1\\XXXXXX~1\\DOCUME~1";
    auto semCurto = [](std::wstring_view) { return std::wstring(); };
    auto comCurto = [&](std::wstring_view) { return curto; };
    wchar_t bw[MAX_PATH];
    SF_CHECK(hl::copy_redirect_path_w(longo, bw, MAX_PATH, semCurto) == hl::RedirectCopy::Fail,
             "bug35: caminho longo sem nome curto falha em vez de devolver um caminho cortado");
    SF_CHECK(hl::copy_redirect_path_w(longo, bw, MAX_PATH, comCurto) == hl::RedirectCopy::Ok && curto == bw,
             "bug35: caminho longo usa o nome curto 8.3");
    char ba[MAX_PATH];
    const std::wstring chines = L"C:\\Users\\\u674e\u96f7\\SplitForge\\P2\\Documents";
    const auto ra = hl::copy_redirect_path_a(chines, ba, MAX_PATH, 1252, semCurto);
    SF_CHECK(ra == hl::RedirectCopy::Fail, "bug35: versão A não devolve caminho com '?' nem a pasta real");
    const auto rb = hl::copy_redirect_path_a(chines, ba, MAX_PATH, 1252, comCurto);
    SF_CHECK(rb == hl::RedirectCopy::Ok && std::string(ba) == sf::wide_to_utf8(curto), "bug35: versão A usa o nome curto");
    SF_CHECK(hl::copy_redirect_path_a(L"C:\\Jogos\\P2", ba, MAX_PATH, 1252, semCurto) == hl::RedirectCopy::Ok &&
                 std::string(ba) == "C:\\Jogos\\P2",
             "bug35: caminho comum continua igual");
}

// Bug 36: o servidor Photon não reconhecia fragmento retransmitido depois que a mensagem já tinha sido montada.
// Quando o ACK do servidor se perdia e o cliente reenviava os fragmentos, a mensagem inteira era montada e
// executada DE NOVO: RPC/evento/operação em dobro (ex.: item comprado duas vezes, dano aplicado duas vezes).
void bug36_fragmentos_reenviados_executam_de_novo(const fs::path&) {
    sf::photon::PhotonLocalServer srv;
    sf::photon::PhotonServerConfig pc;
    pc.nameServerPort   = 48468;
    pc.masterServerPort = 48465;
    pc.gameServerPort   = 48466;
    pc.enableTcp        = false;
    std::string err;
    if (!srv.start(pc, &err)) {
        SF_CHECK(false, "bug36: servidor Photon abriu: " + err);
        return;
    }
    PhotonMini c;
    photon_entrar(c, 48466, "76561197960200036", "SALA_B36");
    // RaiseEvent para todos (inclusive quem mandou): cada execução conta um evento repassado
    sf::photon::OperationRequest ev;
    ev.opCode      = 253;
    ev.params[244] = sf::photon::PhotonValue::make_byte(7);
    ev.params[246] = sf::photon::PhotonValue::make_byte(1);
    ev.params[245] = sf::photon::PhotonValue::make_string(std::string(300, 'z'));
    auto body = sf::photon::serialize_operation_request(sf::photon::ProtocolVersion::V18, ev);
    std::vector<uint8_t> msg(2 + body.size());
    msg[0] = 0xF3;
    msg[1] = 2;
    std::memcpy(msg.data() + 2, body.data(), body.size());
    const uint32_t total = static_cast<uint32_t>(msg.size());
    const uint32_t meio  = total / 2;
    auto be = [](std::vector<uint8_t>& v, uint32_t x) {
        v.push_back(static_cast<uint8_t>(x >> 24));
        v.push_back(static_cast<uint8_t>(x >> 16));
        v.push_back(static_cast<uint8_t>(x >> 8));
        v.push_back(static_cast<uint8_t>(x));
    };
    const uint32_t seqBase = c.seq;
    auto enviar_fragmentos = [&]() {
        c.seq = seqBase;
        const uint32_t start = seqBase + 1;
        for (uint32_t n = 0; n < 2; ++n) {
            const uint32_t off = n == 0 ? 0 : meio;
            const uint32_t len = n == 0 ? meio : total - meio;
            std::vector<uint8_t> f;
            be(f, start);
            be(f, 2);
            be(f, n);
            be(f, total);
            be(f, off);
            f.insert(f.end(), msg.begin() + off, msg.begin() + off + len);
            c.send_cmd(8, 0, f);
        }
    };
    Sleep(200);
    const uint64_t antes = srv.get_stats().eventsRelayed;
    enviar_fragmentos();
    Sleep(150);
    enviar_fragmentos();  // o ACK "se perdeu": o cliente reenvia os mesmos fragmentos (mesmos números)
    Sleep(150);
    enviar_fragmentos();
    Sleep(400);
    const uint64_t vezes = srv.get_stats().eventsRelayed - antes;
    SF_CHECK(vezes == 1, "bug36: mensagem fragmentada reenviada é executada uma vez só (" + std::to_string(vezes) + "x)");
    c.close();
    srv.stop();
}

// Bug 37: o guardião de janelas recolocava a janela no lugar a cada evento de "moveu". Com um jogo que tem tamanho
// mínimo maior que o pedaço da tela (WM_GETMINMAXINFO), cada SetWindowPos gerava outro "moveu" fora do lugar: laço
// infinito de correções, CPU alta e a janela piscando enquanto durasse a sessão.
void bug37_guardiao_em_laco_sem_freio(const fs::path&) {
    sf::GuardianBrake brake;
    const uintptr_t janela = 0x1234;
    uint64_t t = 100000;
    int correcoes = 0;
    for (int i = 0; i < 1000; ++i, t += 2) {  // 1000 eventos de "moveu" em 2 s
        if (brake.should_correct(janela, t)) ++correcoes;
    }
    SF_CHECK(correcoes <= 10, "bug37: janela que não aceita o tamanho não é corrigida sem parar (" +
                                  std::to_string(correcoes) + " correções em 2 s)");
    SF_CHECK(brake.should_correct(janela, t + 60000), "bug37: depois de um tempo o guardião tenta de novo");
    SF_CHECK(brake.should_correct(0x5678, t), "bug37: o freio de uma janela não trava as outras");
}

// Bug 38: quando todos os jogos fechavam sozinhos, o tick() da sessão (chamado pela thread da INTERFACE) rodava o
// encerramento inteiro ali mesmo: restaurar backups, limpar workspaces e esperar processos. A janela congelava por
// segundos ("Não está respondendo"); o botão Encerrar já fazia isso em segundo plano.
void bug38_fim_natural_congela_a_interface(const fs::path&) {
    sf::SessionManager sm;
    sf::ActiveInstance inst;
    inst.alive = false;
    sm.test_set_instances({inst});
    sm.test_set_running(true);
    sm.tick();
    SF_CHECK(sm.is_running() && sm.natural_end_pending(),
             "bug38: fim natural só é sinalizado no tick (o encerramento pesado não roda na thread da interface)");
    sm.test_set_running(false);
}

// Bug 39: cada abertura do SplitForge criava um splitforge_<data>.log e cada sessão uma pasta session_<data> (com os
// logs do hook de cada jogo), e nada era apagado: com o tempo, centenas de arquivos e pastas acumulando no AppData.
void bug39_logs_acumulam_sem_limite(const fs::path& root) {
    std::error_code ec;
    const fs::path dir = root / L"bug39_logs";
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    for (int i = 0; i < 40; ++i) {
        char nome[64];
        std::snprintf(nome, sizeof(nome), "splitforge_2025%02d%02d_101010.log", 1 + i / 28, 1 + i % 28);
        std::ofstream(dir / nome) << "x";
        std::snprintf(nome, sizeof(nome), "session_2025%02d%02d_101010", 1 + i / 28, 1 + i % 28);
        fs::create_directories(dir / nome / L"P1", ec);
        std::ofstream(dir / nome / L"P1" / L"hook.log") << "x";
    }
    std::ofstream(dir / L"leia-me.txt") << "não é log";
    const fs::path original = sf::Logger::instance().logs_root();
    sf::Logger::instance().init(dir);
    int logs = 0, sessoes = 0;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::wstring n = e.path().filename().wstring();
        if (n.rfind(L"splitforge_", 0) == 0) ++logs;
        if (n.rfind(L"session_", 0) == 0) ++sessoes;
    }
    SF_CHECK(logs <= 21 && sessoes <= 20, "bug39: logs antigos são apagados (" + std::to_string(logs) + " logs, " +
                                              std::to_string(sessoes) + " sessões)");
    SF_CHECK(fs::exists(dir / L"leia-me.txt"), "bug39: só apaga o que é log do SplitForge");
    SF_CHECK(fs::exists(dir / L"session_20250212_101010"), "bug39: mantém as sessões mais novas");
    sf::Logger::instance().init(original);
    fs::remove_all(dir, ec);
}

// Bug 40: capas da Steam. (1) Sem internet, todos os downloads falhavam e mesmo assim o carimbo ".checked" era gravado:
// a capa nunca mais era buscada, nem depois de a internet voltar. (2) Se a conexão caía no meio do download, o
// pedaço recebido (que começa com a assinatura de JPEG) era salvo como a capa: imagem cortada/corrompida para sempre.
void bug40_capa_offline_ou_cortada(const fs::path& root) {
    std::error_code ec;
    const fs::path cache = root / L"bug40_art";
    fs::remove_all(cache, ec);
    // (1) servidor fora do ar: porta fechada
    SOCKET tmp = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    bind(tmp, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    int al = sizeof(a);
    getsockname(tmp, reinterpret_cast<sockaddr*>(&a), &al);
    const uint16_t fechada = ntohs(a.sin_port);
    closesocket(tmp);
    sf::set_art_cdn_host_for_tests(L"127.0.0.1", fechada, false);
    sf::GameArtPaths art;
    sf::fetch_missing_steam_cdn_art(4000, cache, art);
    SF_CHECK(!fs::exists(cache / L"4000" / L".checked"), "bug40: sem internet não grava o carimbo (tenta de novo depois)");

    // (2) servidor que corta a resposta no meio
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in la{};
    la.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &la.sin_addr);
    bind(ls, reinterpret_cast<sockaddr*>(&la), sizeof(la));
    listen(ls, 4);
    int ll = sizeof(la);
    getsockname(ls, reinterpret_cast<sockaddr*>(&la), &ll);
    std::thread srv([ls]() {
        for (int n = 0; n < 3; ++n) {
            fd_set rf;
            FD_ZERO(&rf);
            FD_SET(ls, &rf);
            timeval tv{3, 0};
            if (select(0, &rf, nullptr, nullptr, &tv) <= 0) break;
            SOCKET c = accept(ls, nullptr, nullptr);
            if (c == INVALID_SOCKET) break;
            char req[2048];
            recv(c, req, sizeof(req), 0);
            std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: 50000\r\nConnection: close\r\n\r\n";
            std::string corpo(4000, 'j');
            corpo[0] = static_cast<char>(0xFF);
            corpo[1] = static_cast<char>(0xD8);
            corpo[2] = static_cast<char>(0xFF);
            resp += corpo;
            send(c, resp.data(), static_cast<int>(resp.size()), 0);
            closesocket(c);  // cai no meio: faltam 46000 bytes
        }
    });
    sf::set_art_cdn_host_for_tests(L"127.0.0.1", ntohs(la.sin_port), false);
    sf::GameArtPaths art2;
    sf::fetch_missing_steam_cdn_art(4001, cache, art2);
    srv.join();
    closesocket(ls);
    SF_CHECK(!fs::exists(cache / L"4001" / L"library_hero.jpg") && art2.heroPath.empty(),
             "bug40: download cortado no meio não é salvo como capa");
    sf::set_art_cdn_host_for_tests(L"", 0, true);
    fs::remove_all(cache, ec);
}

// Bug 41: o cache da biblioteca só olhava a data da pasta de cima do jogo. Colocar o OnlineFix (ou trocar o .exe)
// numa subpasta, como Binaries\\Win64, não muda essa data: o SplitForge continuava achando que o jogo não tinha
// OnlineFix e lançava do jeito errado até alguém mandar "reescanear tudo".
void bug41_cache_da_biblioteca_com_flags_velhas(const fs::path& root) {
    std::error_code ec;
    const fs::path lib  = root / L"bug41_lib";
    fs::remove_all(lib, ec);
    const fs::path game = lib / L"JogoCache41";
    const fs::path bin  = game / L"Binaries" / L"Win64";
    fs::create_directories(bin, ec);
    write_minimal_pe_exe(bin / L"JogoCache41.exe", true, 1024 * 1024);
    fs::create_directories(game / L"Content" / L"Paks", ec);
    std::ofstream(game / L"Content" / L"Paks" / L"JogoCache41-WindowsNoEditor.pak", std::ios::binary) << std::string(4096, 'p');
    sf::GameLibrary glib;
    sf::AppSettings st;
    st.autoScanExternalGames = false;
    st.customScanFolders.push_back(lib);
    const fs::path cache = root / L"bug41_cache.json";
    fs::remove(cache, ec);
    auto achar = [&](bool forcar) -> const sf::GameEntry* {
        static std::vector<sf::GameEntry> jogos;
        jogos = glib.scan_all_games(st, cache, forcar);
        for (const auto& g : jogos) {
            if (g.installDir == game) return &g;
        }
        return nullptr;
    };
    const sf::GameEntry* g1 = achar(true);
    SF_CHECK(g1 && !g1->hasOnlineFix, "bug41: jogo encontrado, ainda sem OnlineFix");
    Sleep(50);
    std::ofstream(bin / L"OnlineFix64.dll", std::ios::binary) << std::string(256, 'o');
    const sf::GameEntry* g2 = achar(false);
    SF_CHECK(g2 && g2->hasOnlineFix, "bug41: OnlineFix colocado na pasta do .exe aparece sem reescanear tudo");
    fs::remove_all(lib, ec);
    fs::remove(cache, ec);
}

// Bug 42: o servidor Photon abria as portas UDP com SO_REUSEADDR. No Windows isso deixa o bind "dar certo" mesmo com
// outro programa (outro SplitForge aberto, o servidor Photon de outro app) já na porta: os dois ficavam com a mesma
// porta e cada pacote ia para um deles ao acaso. Conexões falhando sem explicação, e o aviso "feche o outro programa"
// nunca aparecia.
void bug42_servidor_photon_divide_porta_ocupada(const fs::path&) {
    SOCKET ocupa = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    bind(ocupa, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    int al = sizeof(a);
    getsockname(ocupa, reinterpret_cast<sockaddr*>(&a), &al);
    const uint16_t porta = ntohs(a.sin_port);
    sf::photon::PhotonLocalServer srv;
    sf::photon::PhotonServerConfig pc;
    pc.nameServerPort   = porta;
    pc.masterServerPort = 48475;
    pc.gameServerPort   = 48476;
    pc.enableTcp        = false;
    pc.bindAltUdpPorts  = false;
    std::string err;
    const bool abriu = srv.start(pc, &err);
    SF_CHECK(!abriu && !err.empty(), "bug42: porta UDP já ocupada por outro programa é recusada com aviso");
    if (abriu) srv.stop();
    closesocket(ocupa);
}

// Bug 43: no convite do DirectNet, o candidato de LAN do Host (IP 192.168.x) ia com a porta PÚBLICA vista pelo STUN.
// Quando o roteador troca a porta (comum em CGNAT e em muitos roteadores), o amigo na mesma rede tentava
// 192.168.x:porta_pública, que não existe na LAN, e não conectava direto (ou nem conectava).
void bug43_candidato_lan_com_porta_publica(const fs::path&) {
    sf::DirectInvite inv;
    inv.hostIpv4      = "203.0.113.7";
    inv.v4Port        = 61234;  // porta pública (mapeada pelo NAT)
    inv.v6Port        = 0;
    inv.hostLanIpv4   = "192.168.0.20";
    inv.lanPort       = 47590;  // porta de verdade do socket do Host
    inv.sessionKeyHex = std::string(32, 'a');
    sf::DirectInvite lido;
    const bool ok = sf::DirectNat::decode_direct_invite(sf::DirectNat::encode_direct_invite(inv), lido);
    SF_CHECK(ok && sf::direct_invite_lan_port(lido) == 47590,
             "bug43: o amigo na LAN tenta o Host na porta local, não na pública (" +
                 std::to_string(sf::direct_invite_lan_port(lido)) + ")");
    // Convite antigo (11 campos, sem a porta local) continua aceito
    const std::string antigo = "SF3|-|203.0.113.7|0|61234|192.168.0.20|" + std::string(32, 'b') + "|47584|5058|0|4";
    sf::DirectInvite velho;
    SF_CHECK(sf::DirectNat::decode_direct_invite(antigo, velho) && sf::direct_invite_lan_port(velho) == 61234,
             "bug43: convite antigo continua funcionando");
}

// Bug 44: o mesmo do bug 43 no sentido contrário. O código de retorno SFP (Convidado -> Host, para o hole punch) levava
// o IP da LAN do Convidado com a porta PÚBLICA; o Host na mesma rede batia numa porta que não existe na LAN.
void bug44_retorno_sfp_lan_com_porta_publica(const fs::path&) {
    sf::PunchReturnCode pr;
    pr.guestIpv4    = "203.0.113.9";
    pr.v4Port       = 62000;
    pr.guestLanIpv4 = "192.168.0.31";
    pr.lanPort      = 51000;
    sf::PunchReturnCode lido;
    const bool ok = sf::DirectNat::decode_punch_return(sf::DirectNat::encode_punch_return(pr), lido);
    SF_CHECK(ok && sf::punch_return_lan_port(lido) == 51000,
             "bug44: o Host tenta o Convidado da LAN na porta local (" + std::to_string(sf::punch_return_lan_port(lido)) + ")");
    sf::PunchReturnCode velho;
    SF_CHECK(sf::DirectNat::decode_punch_return("SFP|-|203.0.113.9|0|62000|192.168.0.31", velho) &&
                 sf::punch_return_lan_port(velho) == 62000,
             "bug44: código SFP antigo continua aceito");
}

// Bug 45: patch de registro de um perfil numa chave que não existia (ex.: HKCU\\Software\\Estudio\\Jogo) criava a
// chave; ao encerrar, a restauração apagava só os valores e deixava as chaves vazias para sempre no registro.
void bug45_restauracao_deixa_chave_vazia(const fs::path& root) {
    const std::wstring base = L"Software\\SplitForgeTesteBug45";
    RegDeleteTreeW(HKEY_CURRENT_USER, base.c_str());
    std::error_code ec;
    {
        sf::BackupJournal journal(root / L"bug45_journal");
        journal.init_session("bug45");
        sf::PatchOperation op;
        op.regValueName = "Resolucao";
        op.regValue     = "1280";
        op.regValueType = "dword";
        std::string err;
        const bool ok = sf::ConfigPatcher::patch_hkcu_registry("Software\\SplitForgeTesteBug45\\Jogo", {op},
                                                              sf::TemplateVars{}, journal, &err);
        SF_CHECK(ok, "bug45: patch de registro aplicado: " + err);
        journal.restore_all(&err);
    }
    HKEY h = nullptr;
    const bool sobrou = RegOpenKeyExW(HKEY_CURRENT_USER, base.c_str(), 0, KEY_READ, &h) == ERROR_SUCCESS;
    if (h) RegCloseKey(h);
    SF_CHECK(!sobrou, "bug45: chave criada pelo SplitForge some na restauração");

    // Chave que já existia (do próprio jogo) continua lá
    HKEY pre = nullptr;
    RegCreateKeyExW(HKEY_CURRENT_USER, (base + L"\\Jogo").c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &pre, nullptr);
    if (pre) RegCloseKey(pre);
    {
        sf::BackupJournal journal(root / L"bug45_journal2");
        journal.init_session("bug45b");
        sf::PatchOperation op;
        op.regValueName = "Resolucao";
        op.regValue     = "720";
        op.regValueType = "dword";
        std::string err;
        sf::ConfigPatcher::patch_hkcu_registry("Software\\SplitForgeTesteBug45\\Jogo", {op}, sf::TemplateVars{}, journal, &err);
        journal.restore_all(&err);
    }
    h = nullptr;
    const bool ficou = RegOpenKeyExW(HKEY_CURRENT_USER, (base + L"\\Jogo").c_str(), 0, KEY_READ, &h) == ERROR_SUCCESS;
    if (h) RegCloseKey(h);
    SF_CHECK(ficou, "bug45: chave que já existia antes da sessão não é apagada");
    RegDeleteTreeW(HKEY_CURRENT_USER, base.c_str());
    fs::remove_all(root / L"bug45_journal", ec);
    fs::remove_all(root / L"bug45_journal2", ec);
}

// Bug 46: no servidor Photon, a fila de envio TCP de um cliente crescia sem limite. Um jogo travado (ou que parou
// de ler o socket) continuava recebendo eventos e pongs, e a memória do SplitForge subia até acabar.
void bug46_fila_tcp_photon_sem_limite(const fs::path&) {
    sf::photon::PhotonLocalServer srv;
    sf::photon::PhotonServerConfig cfg;
    cfg.nameServerPort   = 0;
    cfg.masterServerPort = 0;
    cfg.gameServerPort   = 0;
    cfg.enableTcp        = true;
    cfg.tcpNamePort      = 24733;
    cfg.tcpMasterPort    = 24730;
    cfg.tcpGamePort      = 24731;
    cfg.bindAltUdpPorts  = false;
    std::string err;
    if (!srv.start(cfg, &err)) {
        SF_CHECK(false, "bug46: servidor Photon com TCP subiu: " + err);
        return;
    }
    SOCKET c = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int rcv = 4096;
    setsockopt(c, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcv), sizeof(rcv));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(24733);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const bool conectou = connect(c, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0;
    SF_CHECK(conectou, "bug46: cliente TCP conectou no servidor Photon");
    if (conectou) {
        // 12 MB de pings (5 bytes cada) sem nunca ler os pongs (9 bytes cada): ~21 MB de resposta parada
        u_long nb = 1;
        ioctlsocket(c, FIONBIO, &nb);
        std::vector<uint8_t> pings(64 * 1024);
        for (size_t i = 0; i + 5 <= pings.size(); i += 5) pings[i] = 0xF0;
        const size_t chunk = pings.size() - pings.size() % 5;
        size_t enviado = 0;
        const uint64_t ate = GetTickCount64() + 8000;
        while (enviado < 12u * 1024 * 1024 && GetTickCount64() < ate) {
            const int n = send(c, reinterpret_cast<const char*>(pings.data()), static_cast<int>(chunk), 0);
            if (n > 0) {
                enviado += static_cast<size_t>(n);
                if (n % 5 != 0) {  // completa o ping cortado para o enquadramento continuar certo
                    int falta = 5 - n % 5;
                    while (falta > 0 && GetTickCount64() < ate) {
                        const int m = send(c, reinterpret_cast<const char*>(pings.data()) + (n % 5), falta, 0);
                        if (m > 0) falta -= m; else Sleep(1);
                    }
                }
            } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
                Sleep(1);
            } else {
                break;  // conexão derrubada pelo servidor: também resolve
            }
        }
        Sleep(400);
    }
    const auto st = srv.get_stats();
    SF_CHECK(st.tcpTxBacklogPeak <= 5u * 1024 * 1024,
             "bug46: fila de envio TCP de um cliente que não lê fica limitada (pico " +
                 std::to_string(st.tcpTxBacklogPeak / 1024) + " KB)");
    closesocket(c);
    srv.stop();
}

// Bug 47: o servidor Photon guardava todo token que o cliente mandava no Authenticate (qualquer texto, de qualquer
// tamanho) e só limpava os de mais de 1 hora. Um jogo que reautentica em loop (ou um programa na LAN) fazia a memória
// crescer sem limite durante a sessão.
void bug47_tokens_photon_sem_limite(const fs::path&) {
    sf::photon::PhotonLocalServer srv;
    sf::photon::PhotonServerConfig pc;
    pc.nameServerPort   = 48658;
    pc.masterServerPort = 48655;
    pc.gameServerPort   = 48656;
    pc.enableTcp        = false;
    pc.bindAltUdpPorts  = false;
    std::string err;
    if (!srv.start(pc, &err)) {
        SF_CHECK(false, "bug47: servidor Photon abriu: " + err);
        return;
    }
    PhotonMini c;
    const bool ok = c.open(48655) && c.connect_and_init();
    SF_CHECK(ok, "bug47: cliente conectou");
    if (ok) {
        const std::string recheio(600, 'x');  // metade dos tokens enormes, metade curtos e todos diferentes
        for (int i = 0; i < 1500; ++i) {
            sf::photon::OperationRequest a;
            a.opCode      = 230;
            a.params[224] = sf::photon::PhotonValue::make_string("peak-test");
            a.params[220] = sf::photon::PhotonValue::make_string("3.1");
            a.params[221] = sf::photon::PhotonValue::make_string("TOK" + std::to_string(i) + (i % 2 ? recheio : std::string()));
            c.send_op(2, a);
            sf::photon::OperationResponse r;
            c.recv_op_response(r);
        }
    }
    Sleep(300);
    const auto st = srv.get_stats();
    SF_CHECK(st.authTokensCached <= 512,
             "bug47: cache de tokens fica limitado (" + std::to_string(st.authTokensCached) + " guardados)");
    c.close();
    srv.stop();
}

// Bug 48: jogo que fecha sem avisar e abre de novo saindo pela MESMA porta (comum em loopback) mandava um Connect novo
// e o servidor Photon continuava a sessão velha: as sequências confiáveis 1, 2, 3... da sessão nova eram tomadas
// como "repetidas" e descartadas, e o jogo ficava preso em "Conectando..." até o servidor expirar o par (60 s).
void bug48_reconexao_mesma_porta_photon(const fs::path&) {
    sf::photon::PhotonLocalServer srv;
    sf::photon::PhotonServerConfig pc;
    pc.nameServerPort   = 48758;
    pc.masterServerPort = 48755;
    pc.gameServerPort   = 48756;
    pc.enableTcp        = false;
    pc.bindAltUdpPorts  = false;
    std::string err;
    if (!srv.start(pc, &err)) {
        SF_CHECK(false, "bug48: servidor Photon abriu: " + err);
        return;
    }
    PhotonMini c;
    const int32_t a1 = photon_entrar(c, 48756, "76561197960200048", "SALA_B48");
    SF_CHECK(a1 == 1, "bug48: primeira sessão entrou na sala");
    // O jogo "reinicia": mesmo socket (mesma porta de origem), contadores do zero, sem Disconnect
    c.seq = 0;
    c.peerId = 0xFFFF;
    {  // o processo novo não veria o que estava na fila do velho: esvazia o socket
        DWORD curto = 150;
        setsockopt(c.sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&curto), sizeof(curto));
        char lixo[2048];
        while (recvfrom(c.sock, lixo, sizeof(lixo), 0, nullptr, nullptr) > 0) {}
        DWORD normal = 1200;
        setsockopt(c.sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&normal), sizeof(normal));
    }
    const bool reabriu = c.connect_and_init();
    SF_CHECK(reabriu, "bug48: Connect novo pela mesma porta é atendido como sessão nova");
    if (reabriu) {
        sf::photon::OperationRequest a;
        a.opCode      = 230;
        a.params[224] = sf::photon::PhotonValue::make_string("peak-test");
        a.params[220] = sf::photon::PhotonValue::make_string("3.1");
        a.params[225] = sf::photon::PhotonValue::make_string("76561197960200048");
        c.send_op(2, a);
        sf::photon::OperationResponse r;
        bool ok = false;
        for (int i = 0; i < 4 && !ok; ++i) ok = c.recv_op_response(r) && r.opCode == 230;
        sf::photon::OperationRequest jg;
        jg.opCode      = 226;
        jg.params[255] = sf::photon::PhotonValue::make_string("SALA_B48");
        jg.params[215] = sf::photon::PhotonValue::make_byte(1);
        c.send_op(2, jg);
        bool entrou = false;
        for (int i = 0; i < 4 && !entrou; ++i) entrou = c.recv_op_response(r) && r.opCode == 226;
        SF_CHECK(ok && entrou && r.returnCode == 0 && r.params[252].i32Arr.size() == 1,
                 "bug48: sessão nova entra na sala sem o ator fantasma da velha (" +
                     std::to_string(r.params[252].i32Arr.size()) + " na sala)");
    }
    c.close();
    srv.stop();
}

// Bug 49: com o controle do jogador desligado (ou a pilha acabou), cada joyGetPosEx do jogo (60 a 250 vezes por
// segundo) refazia a varredura inteira dos 16 joyIDs com joyGetDevCaps, que é lenta: o jogo engasgava sem parar até
// o controle voltar.
void bug49_winmm_varre_a_cada_leitura(const fs::path&) {
    sf::hook::logic::JoyRescanThrottle t;
    int varreduras = 0;
    for (unsigned long long ms = 10000; ms < 11000; ms += 16) {  // 1 s de leituras a 60 Hz
        if (t.allow(ms)) ++varreduras;
    }
    SF_CHECK(varreduras <= 2, "bug49: controle desligado varre os joysticks no máximo ~1x por segundo (" +
                                  std::to_string(varreduras) + " varreduras em 1 s)");
    // Logo que o controle some, a primeira tentativa vale na hora (troca de joyID por hot-plug)
    sf::hook::logic::JoyRescanThrottle t2;
    SF_CHECK(t2.allow(500), "bug49: a primeira nova varredura acontece na hora");
}

// Bug 50: durante a sessão, a cada segundo o SplitForge tirava uma foto de TODOS os processos do Windows
// (CreateToolhelp32Snapshot, centenas de processos) só para descobrir filhos novos dos jogos, mesmo quando o job da
// sessão não tinha nenhum processo novo. Custo de CPU constante e à toa enquanto se joga.
void bug50_foto_de_processos_a_cada_segundo(const fs::path&) {
    std::vector<sf::ActiveInstance> insts(1);
    insts[0].pid   = GetCurrentProcessId();
    insts[0].alive = true;
    insts[0].familyPids.insert(insts[0].pid);
    sf::SessionManager sm;
    sm.test_set_instances(std::move(insts));
    const uint64_t antes = sf::SessionManager::process_snapshot_count();
    for (int i = 0; i < 5; ++i) sm.test_refresh_families();
    const uint64_t fotos = sf::SessionManager::process_snapshot_count() - antes;
    SF_CHECK(fotos == 0, "bug50: sem processo novo no job, nenhuma foto dos processos do Windows (" +
                             std::to_string(fotos) + " em 5 rodadas)");
    sm.test_set_instances({});
}

// Bug 51: o patch de INI/JSON regravava o arquivo sem a marca UTF-8 (BOM) que ele tinha, e o JSON em UTF-16 virava
// UTF-8. Jogos que leem o arquivo do jeito em que o gravaram (UTF-16 no .NET, BOM obrigatório em alguns motores)
// passavam a ler lixo ou voltavam a configuração ao padrão.
void bug51_patch_perde_codificacao(const fs::path& root) {
    const fs::path dir = root / L"bug51";
    std::error_code ec;
    fs::create_directories(dir, ec);
    auto ler = [](const fs::path& p) {
        std::ifstream f(p, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    };
    auto gravar = [](const fs::path& p, const std::string& b) {
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        f << b;
    };
    const std::string bom = "\xEF\xBB\xBF";
    // INI com BOM
    const fs::path ini = dir / L"video.ini";
    gravar(ini, bom + "[Video]\r\nWidth=800\r\n");
    sf::PatchOperation op;
    op.section  = "Video";
    op.key      = "Width";
    op.iniValue = "1280";
    std::string err;
    SF_CHECK(sf::ConfigPatcher::patch_ini_file(ini, {op}, sf::TemplateVars{}, &err), "bug51: patch do INI: " + err);
    const std::string iniOut = ler(ini);
    SF_CHECK(iniOut.rfind(bom, 0) == 0 && iniOut.find("Width=1280") != std::string::npos,
             "bug51: INI continua com o BOM UTF-8 depois do patch");
    // JSON com BOM
    const fs::path js = dir / L"cfg.json";
    gravar(js, bom + "{\"res\": 1}");
    sf::PatchOperation jop;
    jop.path  = "res";
    jop.value = 2;
    SF_CHECK(sf::ConfigPatcher::patch_json_file(js, {jop}, sf::TemplateVars{}, &err), "bug51: patch do JSON: " + err);
    const std::string jsOut = ler(js);
    SF_CHECK(jsOut.rfind(bom, 0) == 0, "bug51: JSON continua com o BOM UTF-8 depois do patch");
    // JSON em UTF-16
    const fs::path js16 = dir / L"cfg16.json";
    {
        const std::wstring w = L"{\"res\": 1}";
        std::string b = "\xFF\xFE";
        b.append(reinterpret_cast<const char*>(w.data()), w.size() * sizeof(wchar_t));
        gravar(js16, b);
    }
    SF_CHECK(sf::ConfigPatcher::patch_json_file(js16, {jop}, sf::TemplateVars{}, &err), "bug51: patch do JSON UTF-16: " + err);
    const std::string js16Out = ler(js16);
    SF_CHECK(js16Out.size() >= 2 && static_cast<unsigned char>(js16Out[0]) == 0xFF &&
                 static_cast<unsigned char>(js16Out[1]) == 0xFE,
             "bug51: JSON em UTF-16 continua em UTF-16 depois do patch");
    fs::remove_all(dir, ec);
}

// Bug 52: no patch de INI, um cabeçalho de seção com comentário no fim ("[Video] ; gráficos") não era reconhecido.
// As chaves dele ficavam "sem seção", o patch criava um segundo [Video] no fim do arquivo e o jogo continuava lendo o
// valor antigo (o primeiro [Video] vence na maioria dos leitores de INI).
void bug52_secao_ini_com_comentario(const fs::path& root) {
    const fs::path dir = root / L"bug52";
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path ini = dir / L"game.ini";
    {
        std::ofstream f(ini, std::ios::binary | std::ios::trunc);
        f << "[Video] ; graficos\r\nWidth=800\r\n[Audio]\r\nVol=5\r\n";
    }
    sf::PatchOperation op;
    op.section  = "Video";
    op.key      = "Width";
    op.iniValue = "1280";
    std::string err;
    sf::ConfigPatcher::patch_ini_file(ini, {op}, sf::TemplateVars{}, &err);
    std::ifstream f(ini, std::ios::binary);
    const std::string out((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    size_t secoes = 0;
    for (size_t p = out.find("[Video]"); p != std::string::npos; p = out.find("[Video]", p + 1)) ++secoes;
    SF_CHECK(secoes == 1 && out.find("Width=800") == std::string::npos && out.find("Width=1280") != std::string::npos,
             "bug52: seção com comentário no cabeçalho recebe o valor novo, sem [Video] duplicado");
    f.close();
    fs::remove_all(dir, ec);
}

// Bug 53: no patch de registro de um perfil, o valor DWORD era lido com stoul em base 10. "0x10" (como quase todo
// tweak de registro é escrito) virava 0, e lixo ("1280px", "abc") gravava 0 ou só o começo, sem nenhum aviso: o jogo
// abria com a opção desligada ou com resolução 0.
void bug53_dword_hex_vira_zero(const fs::path& root) {
    const std::wstring base = L"Software\\SplitForgeTesteBug53";
    RegDeleteTreeW(HKEY_CURRENT_USER, base.c_str());
    std::error_code ec;
    auto ler = [&](const wchar_t* nome) -> DWORD {
        DWORD v = 0xDEADBEEF, sz = sizeof(v);
        RegGetValueW(HKEY_CURRENT_USER, (base + L"\\Jogo").c_str(), nome, RRF_RT_REG_DWORD, nullptr, &v, &sz);
        return v;
    };
    {
        sf::BackupJournal journal(root / L"bug53_journal");
        journal.init_session("bug53");
        sf::PatchOperation hex;
        hex.regValueName = "Flags";
        hex.regValue     = "0x10";
        hex.regValueType = "dword";
        std::string err;
        const bool ok = sf::ConfigPatcher::patch_hkcu_registry("Software\\SplitForgeTesteBug53\\Jogo", {hex},
                                                              sf::TemplateVars{}, journal, &err);
        SF_CHECK(ok && ler(L"Flags") == 16, "bug53: DWORD \"0x10\" gravado como 16 (" + std::to_string(ler(L"Flags")) + ")");
        sf::PatchOperation lixo;
        lixo.regValueName = "Largura";
        lixo.regValue     = "1280px";
        lixo.regValueType = "dword";
        err.clear();
        const bool ok2 = sf::ConfigPatcher::patch_hkcu_registry("Software\\SplitForgeTesteBug53\\Jogo", {lixo},
                                                               sf::TemplateVars{}, journal, &err);
        SF_CHECK(!ok2 && !err.empty(), "bug53: valor DWORD inválido no perfil é recusado com aviso");
        journal.restore_all(&err);
    }
    RegDeleteTreeW(HKEY_CURRENT_USER, base.c_str());
    fs::remove_all(root / L"bug53_journal", ec);
}

// Bug 54: numa sala com PlayerTTL (o jogador que cai fica "inativo" por um tempo para poder voltar), o ator inativo
// nunca expirava. O Photon de verdade manda o Leave definitivo quando o TTL acaba e os outros jogadores apagam o
// personagem dele; aqui o boneco do amigo que saiu ficava parado no mapa até a sala acabar.
void bug54_ator_inativo_nunca_expira(const fs::path&) {
    sf::photon::PhotonLocalServer srv;
    sf::photon::PhotonServerConfig pc;
    pc.nameServerPort   = 48858;
    pc.masterServerPort = 48855;
    pc.gameServerPort   = 48856;
    pc.enableTcp        = false;
    pc.bindAltUdpPorts  = false;
    std::string err;
    if (!srv.start(pc, &err)) {
        SF_CHECK(false, "bug54: servidor Photon abriu: " + err);
        return;
    }
    // A cria a sala com PlayerTTL de 400 ms
    PhotonMini a;
    bool okA = a.open(48856) && a.connect_and_init();
    if (okA) {
        sf::photon::OperationRequest au;
        au.opCode      = 230;
        au.params[224] = sf::photon::PhotonValue::make_string("peak-test");
        au.params[220] = sf::photon::PhotonValue::make_string("3.1");
        au.params[225] = sf::photon::PhotonValue::make_string("76561197960200541");
        a.send_op(2, au);
        sf::photon::OperationResponse r;
        okA = a.recv_op_response(r) && r.returnCode == 0;
        sf::photon::OperationRequest jg;
        jg.opCode      = 226;
        jg.params[255] = sf::photon::PhotonValue::make_string("SALA_B54");
        jg.params[215] = sf::photon::PhotonValue::make_byte(1);
        jg.params[235] = sf::photon::PhotonValue::make_i32(400);
        a.send_op(2, jg);
        okA = okA && a.recv_op_response(r) && r.returnCode == 0;
    }
    PhotonMini b;
    const int32_t nrB = photon_entrar(b, 48856, "76561197960200542", "SALA_B54");
    SF_CHECK(okA && nrB == 2, "bug54: os dois entraram na sala com PlayerTTL");
    // B sai sem voltar (Disconnect): vira inativo; depois do TTL, A precisa receber o Leave definitivo
    b.send_cmd(4, 255, {});
    bool definitivo = false;
    const uint64_t ate = GetTickCount64() + 3000;
    while (!definitivo && GetTickCount64() < ate) {
        sf::photon::EventData ev;
        if (!a.recv_event(ev)) continue;
        if (ev.code != 254) continue;
        const auto it = ev.params.find(233);
        const bool inativo = it != ev.params.end() && it->second.as_bool(false);
        if (!inativo && ev.params[254].as_int() == nrB) definitivo = true;
    }
    SF_CHECK(definitivo, "bug54: depois do PlayerTTL o jogador inativo sai de vez (Leave sem IsInactive)");
    a.close();
    b.close();
    srv.stop();
}

// Bug 55: o servidor Photon executava os comandos confiáveis na ordem em que CHEGAVAM, não na ordem da sequência.
// Com um pacote perdido (LAN, Radmin, Wi-Fi), o seguinte passava na frente e o reenvio do perdido era executado
// depois: "pegou o item" antes de "spawnou o item", propriedades velhas por cima das novas, RPCs trocados.
void bug55_confiaveis_fora_de_ordem(const fs::path&) {
    sf::photon::PhotonLocalServer srv;
    sf::photon::PhotonServerConfig pc;
    pc.nameServerPort   = 48958;
    pc.masterServerPort = 48955;
    pc.gameServerPort   = 48956;
    pc.enableTcp        = false;
    pc.bindAltUdpPorts  = false;
    std::string err;
    if (!srv.start(pc, &err)) {
        SF_CHECK(false, "bug55: servidor Photon abriu: " + err);
        return;
    }
    PhotonMini c;
    const int32_t nr = photon_entrar(c, 48956, "76561197960200055", "SALA_B55");
    SF_CHECK(nr == 1, "bug55: entrou na sala");
    auto evento = [](uint8_t code) {
        sf::photon::OperationRequest ev;
        ev.opCode      = 253;
        ev.params[244] = sf::photon::PhotonValue::make_byte(code);
        ev.params[246] = sf::photon::PhotonValue::make_byte(1);  // para todos, inclusive quem mandou
        return ev;
    };
    // O comando N+1 se perde no caminho: o N+2 chega primeiro e o N+1 vem depois, no reenvio
    const uint32_t base = c.seq;
    c.seq = base + 1;
    c.send_op(2, evento(102));  // sequência base+2
    Sleep(60);
    c.seq = base;
    c.send_op(2, evento(101));  // sequência base+1 (reenvio do perdido)
    c.seq = base + 2;
    std::vector<int> ordem;
    for (int i = 0; i < 6 && ordem.size() < 2; ++i) {
        sf::photon::EventData ev;
        if (c.recv_event(ev) && (ev.code == 101 || ev.code == 102)) ordem.push_back(ev.code);
    }
    SF_CHECK(ordem.size() == 2 && ordem[0] == 101 && ordem[1] == 102,
             "bug55: comandos confiáveis executados na ordem da sequência (" +
                 (ordem.empty() ? std::string("nada") : std::to_string(ordem[0]) + (ordem.size() > 1 ? "," + std::to_string(ordem[1]) : "")) +
                 ")");
    c.close();
    srv.stop();
}

// Bug 56: o cache de eventos da sala (AddToRoomCache, usado pelo PUN para Instantiate e RPCs "buffered") era limitado
// só por QUANTIDADE (10 mil eventos), não por tamanho. Eventos grandes guardados em loop (mapa, inventário, textura)
// enchiam a memória do SplitForge com gigabytes antes de chegar no limite.
void bug56_cache_eventos_sem_limite_de_memoria(const fs::path&) {
    sf::photon::PhotonLocalServer srv;
    sf::photon::PhotonServerConfig pc;
    pc.nameServerPort   = 49058;
    pc.masterServerPort = 49055;
    pc.gameServerPort   = 49056;
    pc.enableTcp        = false;
    pc.bindAltUdpPorts  = false;
    std::string err;
    if (!srv.start(pc, &err)) {
        SF_CHECK(false, "bug56: servidor Photon abriu: " + err);
        return;
    }
    PhotonMini c;
    const int32_t nr = photon_entrar(c, 49056, "76561197960200056", "SALA_B56");
    SF_CHECK(nr == 1, "bug56: entrou na sala");
    const std::string grande(50 * 1024, 'g');
    for (int i = 0; i < 1400; ++i) {  // ~70 MB de eventos guardados no cache
        sf::photon::OperationRequest ev;
        ev.opCode      = 253;
        ev.params[244] = sf::photon::PhotonValue::make_byte(9);
        ev.params[247] = sf::photon::PhotonValue::make_byte(4);  // AddToRoomCache
        ev.params[245] = sf::photon::PhotonValue::make_string(grande);
        c.send_op(2, ev);
        if (i % 50 == 49) Sleep(5);
    }
    Sleep(600);
    const auto st = srv.get_stats();
    SF_CHECK(st.eventCacheBytes > 0 && st.eventCacheBytes <= 33u * 1024 * 1024,
             "bug56: cache de eventos da sala fica limitado em memória (" +
                 std::to_string(st.eventCacheBytes / (1024 * 1024)) + " MB)");
    c.close();
    srv.stop();
}

// Bug 57: na busca de jogos, as pastas que NÃO são jogo (Downloads, Mods, ferramentas dentro da pasta de jogos)
// eram abertas e vasculhadas de novo a cada busca: só o resultado "é jogo" ia para o cache. Com uma pasta de jogos
// cheia de outras coisas, abrir o app ou atualizar a lista lia o disco inteiro de novo toda vez.
void bug57_pastas_recusadas_reescaneadas(const fs::path& root) {
    std::error_code ec;
    const fs::path lib = root / L"bug57_lib";
    fs::remove_all(lib, ec);
    for (int i = 0; i < 4; ++i) {
        const fs::path d = lib / (L"NaoEJogo" + std::to_wstring(i));
        fs::create_directories(d / L"docs", ec);
        std::ofstream(d / L"leia.txt") << "nada aqui";
    }
    sf::GameLibrary glib;
    sf::AppSettings st;
    st.autoScanExternalGames = false;
    st.customScanFolders.push_back(lib);
    const fs::path cache = root / L"bug57_cache.json";
    fs::remove(cache, ec);
    glib.scan_all_games(st, cache, true);
    const uint64_t antes = sf::GameLibrary::folder_probe_count();
    glib.scan_all_games(st, cache, false);
    const uint64_t abertas = sf::GameLibrary::folder_probe_count() - antes;
    SF_CHECK(abertas == 0, "bug57: pastas que não mudaram e já foram recusadas não são vasculhadas de novo (" +
                               std::to_string(abertas) + " abertas)");
    // Pasta recusada que ganhou um jogo volta a ser conferida
    Sleep(30);
    fs::create_directories(lib / L"NaoEJogo0" / L"bin", ec);
    write_minimal_pe_exe(lib / L"NaoEJogo0" / L"Jogo57.exe", true, 1024 * 1024);
    const auto jogos = glib.scan_all_games(st, cache, false);
    bool achou = false;
    for (const auto& g : jogos) achou = achou || g.installDir == lib / L"NaoEJogo0";
    SF_CHECK(achou, "bug57: pasta que ganhou um .exe é conferida de novo e o jogo aparece");
    fs::remove_all(lib, ec);
    fs::remove(cache, ec);
}

// Bug 58: a tela rápida do RetroBat lia os controles mesmo com o SplitForge em segundo plano. Com o EmulationStation
// ou outro programa na frente, apertar B fechava o SplitForge e apertar A começava uma sessão sem ninguém ver.
// E um botão já segurado ao voltar o foco disparava na hora.
void bug58_tela_rapida_aceita_controle_sem_foco(const fs::path&) {
    namespace ul = sf::ui_logic;
    constexpr uint16_t A = 0x1000;
    uint16_t prev = 0;
    SF_CHECK(ul::quick_pad_edges(false, A, prev) == 0, "bug58: sem foco, apertar A não faz nada");
    ul::quick_pad_edges(false, 0, prev);
    ul::quick_pad_edges(false, A, prev);  // segura A enquanto o foco volta
    SF_CHECK(ul::quick_pad_edges(true, A, prev) == 0, "bug58: botão já segurado ao voltar o foco não dispara");
    ul::quick_pad_edges(true, 0, prev);
    SF_CHECK(ul::quick_pad_edges(true, A, prev) == A, "bug58: com foco, apertar A funciona");
}

// Bug 59: aberto pelo RetroBat (tela rápida), o SplitForge desenhava na taxa cheia do monitor o tempo todo, inclusive
// com os jogos da sessão rodando na frente: GPU e CPU disputadas com os jogos à toa (a tela rápida nem lê o controle
// sem foco, e não lê nada durante a sessão).
void bug59_tela_rapida_desenha_na_taxa_cheia(const fs::path&) {
    namespace ul = sf::ui_logic;
    SF_CHECK(ul::quick_mode_needs_full_rate(true, true, false), "bug59: tela rápida em foco continua fluida");
    SF_CHECK(!ul::quick_mode_needs_full_rate(true, false, false), "bug59: tela rápida em segundo plano economiza");
    SF_CHECK(!ul::quick_mode_needs_full_rate(true, true, true), "bug59: durante a sessão a tela rápida não força quadros");
    SF_CHECK(!ul::quick_mode_needs_full_rate(false, true, false), "bug59: fora da tela rápida nada muda");
}

// Bug 60: na tela rápida do RetroBat, o quadro acabava antes de desenhar os avisos: "Não foi possível iniciar",
// "Resolva os itens em vermelho" e o "Fechando conexões..." nunca apareciam. Quem joga pelo controle apertava A e
// nada acontecia, sem saber por quê.
void bug60_tela_rapida_sem_avisos(const fs::path&) {
    namespace ul = sf::ui_logic;
    const auto q = ul::overlays_for_frame(true, false, false);
    SF_CHECK(q.toast, "bug60: tela rápida mostra os avisos (erro ao iniciar etc.)");
    const auto qc = ul::overlays_for_frame(true, false, true);
    SF_CHECK(qc.closing, "bug60: tela rápida mostra o \"Fechando conexões...\"");
    const auto n = ul::overlays_for_frame(false, true, true);
    SF_CHECK(n.toast && n.busy && !n.closing, "bug60: tela normal continua igual (progresso cobre o fechando)");
}

}  // namespace caca_detail

void test_caca_bugs(const fs::path& tempRoot) {
    std::cout << "-- Caça a bugs (09/12) --\n";
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    caca_detail::bug01_nome_latin1_no_manifesto(tempRoot);
    caca_detail::bug02_settings_com_campo_de_tipo_errado(tempRoot);
    caca_detail::bug03_tcp_ocioso_morre_ao_falar(tempRoot);
    caca_detail::bug04_laco_de_1ms_no_fechamento(tempRoot);
    caca_detail::bug05_dados_de_stream_desconhecido_viram_reset(tempRoot);
    caca_detail::bug06_aviso_de_sala_cheia_nunca_some(tempRoot);
    caca_detail::bug07_porta_invalida_no_convite(tempRoot);
    caca_detail::bug09_contador_unico_estreita_janela_anti_replay(tempRoot);
    caca_detail::bug10_chave_publica_dh_fraca(tempRoot);
    caca_detail::bug11_entrar_duas_vezes_cria_fantasma(tempRoot);
    caca_detail::bug12_master_client_inexistente(tempRoot);
    caca_detail::bug13_chave_int64_truncada(tempRoot);
    caca_detail::bug14_array_aninhado_muda_de_tipo(tempRoot);
    caca_detail::bug15_remover_do_cache_ignora_filtro(tempRoot);
    caca_detail::bug16_tcp_photon_quadratico(tempRoot);
    caca_detail::bug17_photon_desiste_do_reenvio_cedo(tempRoot);
    caca_detail::bug18_lista_vazia_zera_isolamento_de_controles(tempRoot);
    caca_detail::bug19_retrobat_compara_so_tamanho(tempRoot);
    caca_detail::bug20_argumento_vazio_some(tempRoot);
    caca_detail::bug21_steam_appid_com_bom_ou_negativo(tempRoot);
    caca_detail::bug22_vdf_escape_e_profundidade(tempRoot);
    caca_detail::bug23_perfil_com_campo_de_tipo_errado(tempRoot);
    caca_detail::bug24_historico_retrobat_com_e_comercial(tempRoot);
    caca_detail::bug25_nomes_iguais_trocam_de_arquivo(tempRoot);
    caca_detail::bug26_textura_liberada_no_meio_do_quadro(tempRoot);
    caca_detail::bug27_controles_acordam_o_app_em_segundo_plano(tempRoot);
    caca_detail::bug28_fechar_nao_espera_tarefas_de_fundo(tempRoot);
    caca_detail::bug29_config_le_dll_todo_quadro(tempRoot);
    caca_detail::bug30_aba_logs_copia_tudo_todo_quadro(tempRoot);
    caca_detail::bug31_toast_mantem_taxa_cheia(tempRoot);
    caca_detail::bug32_mutex_de_jogo_tratado_como_do_sistema(tempRoot);
    caca_detail::bug33_dois_controles_iguais_mesmo_joystick(tempRoot);
    caca_detail::bug34_retangulo_volta_ao_do_lancamento(tempRoot);
    caca_detail::bug35_pasta_redirecionada_truncada_ou_real(tempRoot);
    caca_detail::bug36_fragmentos_reenviados_executam_de_novo(tempRoot);
    caca_detail::bug37_guardiao_em_laco_sem_freio(tempRoot);
    caca_detail::bug38_fim_natural_congela_a_interface(tempRoot);
    caca_detail::bug39_logs_acumulam_sem_limite(tempRoot);
    caca_detail::bug40_capa_offline_ou_cortada(tempRoot);
    caca_detail::bug41_cache_da_biblioteca_com_flags_velhas(tempRoot);
    caca_detail::bug42_servidor_photon_divide_porta_ocupada(tempRoot);
    caca_detail::bug43_candidato_lan_com_porta_publica(tempRoot);
    caca_detail::bug44_retorno_sfp_lan_com_porta_publica(tempRoot);
    caca_detail::bug45_restauracao_deixa_chave_vazia(tempRoot);
    caca_detail::bug46_fila_tcp_photon_sem_limite(tempRoot);
    caca_detail::bug47_tokens_photon_sem_limite(tempRoot);
    caca_detail::bug48_reconexao_mesma_porta_photon(tempRoot);
    caca_detail::bug49_winmm_varre_a_cada_leitura(tempRoot);
    caca_detail::bug50_foto_de_processos_a_cada_segundo(tempRoot);
    caca_detail::bug51_patch_perde_codificacao(tempRoot);
    caca_detail::bug52_secao_ini_com_comentario(tempRoot);
    caca_detail::bug53_dword_hex_vira_zero(tempRoot);
    caca_detail::bug54_ator_inativo_nunca_expira(tempRoot);
    caca_detail::bug55_confiaveis_fora_de_ordem(tempRoot);
    caca_detail::bug56_cache_eventos_sem_limite_de_memoria(tempRoot);
    caca_detail::bug57_pastas_recusadas_reescaneadas(tempRoot);
    caca_detail::bug58_tela_rapida_aceita_controle_sem_foco(tempRoot);
    caca_detail::bug59_tela_rapida_desenha_na_taxa_cheia(tempRoot);
    caca_detail::bug60_tela_rapida_sem_avisos(tempRoot);
}
