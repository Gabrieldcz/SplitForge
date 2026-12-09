#pragma once

#include "core/photon/photon_crypto.hpp"
#include "core/photon/photon_protocol.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace sf::photon {

// Onde o servidor escuta:
//  - Auto: todas as interfaces (amigos via LAN/Radmin/Tailscale/ZeroTier continuam funcionando), mas só aceita
//    origens locais/privadas/VPN (loopback, RFC 1918, 100.64/10, 25.x, 26.x, link-local); internet pública é descartada.
//  - LoopbackOnly: só 127.0.0.1 (tela dividida no mesmo PC e amigos pelo DirectNet, que entrega em loopback).
//  - AllInterfaces: todas as interfaces e qualquer origem (comportamento antigo; use só se precisar mesmo).
enum class PhotonBindScope : uint8_t {
    Auto          = 0,
    LoopbackOnly  = 1,
    AllInterfaces = 2,
};

struct PhotonServerConfig {
    uint16_t nameServerPort   = 5058;
    uint16_t masterServerPort = 5055;
    uint16_t gameServerPort   = 5056;
    bool     bindAltUdpPorts  = true;  // Também escuta, se possível, nas portas UDP alternativas do Photon 27000/27001/27002
    bool     enableTcp        = true;  // Também escuta nas portas TCP do Photon 4533 (Name) / 4530 (Master) / 4531 (Game)
    uint16_t tcpNamePort      = 4533;
    uint16_t tcpMasterPort    = 4530;
    uint16_t tcpGamePort      = 4531;
    std::string advertisedRemoteIpOverride;  // IP de VPN/WAN explícito opcional; vazio = detecta automaticamente pela sub-rede de cada cliente
    PhotonBindScope bindScope         = PhotonBindScope::Auto;
    uint32_t    maxPeersPerServer     = 128;                 // Teto de peers (UDP+TCP) em cada um dos 3 servidores (Name/Master/Game)
    uint32_t    maxFragmentBytes      = 32u * 1024u * 1024u; // Teto GLOBAL de memória para remontar fragmentos UDP
    uint32_t    echoPerSecond         = 64;                  // Ecos 0x7D (RegionPinger) para origens desconhecidas, por segundo
};

struct PhotonServerStats {
    bool     running        = false;
    uint16_t namePort       = 5058;
    uint16_t masterPort     = 5055;
    uint16_t gamePort       = 5056;
    uint32_t connectedPeers = 0;
    uint32_t activeRooms    = 0;
    uint64_t authAccepted   = 0;
    uint64_t eventsRelayed  = 0;
    uint64_t packetsIn      = 0;
    uint64_t packetsOut     = 0;
    uint64_t fragmentBytesInUse = 0;  // Memória reservada agora para remontagem de fragmentos
    uint64_t refusedDatagrams   = 0;  // Datagramas/conexões recusados (origem pública, limite de peers, sem Connect, eco limitado)
    uint64_t tcpTxBacklogPeak   = 0;  // Maior fila de envio TCP já vista num cliente (bytes)
    uint64_t authTokensCached   = 0;  // Tokens de autenticação guardados agora
    uint64_t eventCacheBytes    = 0;  // Memória aproximada dos eventos guardados no cache das salas
    std::string bindAddress;          // "127.0.0.1" ou "0.0.0.0"
};

// Servidor UDP de LoadBalancing do Photon Realtime / PUN2 / Photon Voice embutido e autocontido.
// Roda numa única thread leve em segundo plano (zero CPU quando ocioso via select/WSAPoll).
// Suporta:
//  - Jogadores locais de tela dividida em 127.0.0.1 E amigos remotos em outro estado via Radmin/Tailscale/ZeroTier/LAN
//  - Protocol18 (GpBinaryV18) e Protocol16 (GpBinaryV16) + InitV3 (0xF5) + criptografia DH Oakley768/AES-256
//  - Sem validação pela Steam Web API (elimina o ReturnCode 32755 do Photon no PEAK e em todos os jogos Unity com Photon)
class PhotonLocalServer {
public:
    PhotonLocalServer();
    ~PhotonLocalServer();

    PhotonLocalServer(const PhotonLocalServer&) = delete;
    PhotonLocalServer& operator=(const PhotonLocalServer&) = delete;

    bool start(const PhotonServerConfig& cfg = {}, std::string* outErr = nullptr);
    void stop();

    bool              is_running() const { return running_.load(std::memory_order_acquire); }
    PhotonServerStats get_stats() const;

private:
    struct Impl;

    void server_loop();
    void server_loop_body();

    std::atomic<bool>  running_{false};
    std::atomic<bool>  stopReq_{false};
    PhotonServerConfig cfg_{};
    std::thread        worker_;
    mutable std::mutex statsMu_;
    PhotonServerStats  stats_{};
    Impl*              impl_ = nullptr;
};

}  // namespace sf::photon
