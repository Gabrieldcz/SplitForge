#pragma once

#include "core/network/direct_nat.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sf {

enum class DirectTunnelMode {
    Stopped = 0,
    Host    = 1,
    Guest   = 2,
};

struct DirectTunnelConfig {
    uint16_t    tunnelPort             = 47590;  // Porta UDP criptografada única (0 = efêmera, para testes)
    uint16_t    steamPort              = 47584;  // Porta UDP local de descoberta LAN do Steam
    uint16_t    photonNamePort         = 5058;   // Porta UDP local do NameServer do Photon
    uint16_t    photonMasterPort       = 5055;   // Porta UDP local do MasterServer do Photon
    uint16_t    photonGamePort         = 5056;   // Porta UDP local do GameServer do Photon
    uint16_t    photonTcpNamePort      = 4533;
    uint16_t    photonTcpMasterPort    = 4530;
    uint16_t    photonTcpGamePort      = 4531;
    uint16_t    gamePort               = 0;      // Porta de jogo LAN direta opcional (ex.: 2456 no Valheim)
    int         inviteOffset           = 4;
    bool        probeExternalNat       = true;   // false para testes unitários rápidos só em loopback
    bool        tryUpnpMap             = true;
    bool        deliverLocalBroadcast  = true;   // Também envia para 255.255.255.255 em hosts com várias instâncias
    bool        bindLocalhostGameProxy = true;   // No Guest: também faz bind em 127.0.0.1:<gamePort> para jogos sem hook
    std::string sessionKeyHex;                   // Vazio no Host = gera automaticamente uma chave aleatória de 128 bits
};

struct DirectPeerSummary {
    uint8_t     slot          = 0;        // 1 = Host (127.10.0.1), 2..9 = Guests (127.10.0.2..9)
    std::string virtualIp;                // "127.10.0.<slot>"
    std::string remoteEndpoint;           // "[2804:...]:47590" or "177.x.x.x:53474"
    bool        connected     = false;
    bool        isIpv6        = false;
    int         rttMs         = -1;
    uint64_t    rxPackets     = 0;
    uint64_t    txPackets     = 0;
};

struct DirectTunnelStatus {
    DirectTunnelMode               mode             = DirectTunnelMode::Stopped;
    bool                           running          = false;
    bool                           connected        = false;  // Guest: conectado ao Host; Host: >=1 guest conectado
    uint16_t                       boundV6Port      = 0;
    uint16_t                       boundV4Port      = 0;
    uint16_t                       ctrlRpcPort      = 0;      // Porta UDP em localhost para o RPC TCP/UDP do HookFlag_LanSocketBridge
    uint8_t                        localSlot        = 0;      // 1 no Host, 2..9 no Guest depois de conectado
    int                            rttMs            = -1;
    uint64_t                       encryptedTxPkts  = 0;
    uint64_t                       encryptedRxPkts  = 0;
    uint64_t                       droppedAuthPkts  = 0;
    uint64_t                       refusedPortPkts  = 0;      // TCP/UDP recusados por mirarem uma porta local não anunciada
    uint64_t                       udpRelayed       = 0;
    uint64_t                       tcpStreamsOpened = 0;
    uint64_t                       tcpBytesRelayed  = 0;
    std::string                    activeTransport;           // "IPv6 Direto", "IPv4 Direto", "LAN Direta"
    std::string                    inviteCode;                // Host: SF2|...
    std::string                    punchReturnCode;           // Guest: SFP|... (para hole punch opcional nos dois sentidos)
    NatProbeResult                 natProbe;
    std::vector<DirectPeerSummary> peers;
};

// Helper de criptografia do protocolo exposto para testes unitários isolados (AES-256-CBC com IV aleatório + Encrypt-then-MAC HMAC-SHA256)
bool direct_crypto_derive_keys(const std::string& hexKey32,
                               std::array<uint8_t, 32>& outEncKey,
                               std::array<uint8_t, 32>& outMacKey);
bool direct_crypto_seal(const std::array<uint8_t, 32>& encKey,
                        const std::array<uint8_t, 32>& macKey,
                        uint8_t msgType,
                        const uint8_t* plain,
                        size_t plainLen,
                        std::vector<uint8_t>& outPacket);
bool direct_crypto_open(const std::array<uint8_t, 32>& encKey,
                        const std::array<uint8_t, 32>& macKey,
                        const uint8_t* packet,
                        size_t packetLen,
                        uint8_t& outMsgType,
                        std::vector<uint8_t>& outPlain);

class DirectTunnel {
public:
    DirectTunnel();
    ~DirectTunnel();

    DirectTunnel(const DirectTunnel&) = delete;
    DirectTunnel& operator=(const DirectTunnel&) = delete;

    // O PC do Host vira o servidor P2P criptografado direto (sem Radmin, sem ZeroTier, sem servidor pago)
    bool start_host(const DirectTunnelConfig& cfg, std::string* outErr = nullptr);

    // O PC do Guest conecta direto no Host usando o código de convite SF2|...
    bool start_guest(const DirectInvite& invite, const DirectTunnelConfig& localCfg, std::string* outErr = nullptr);

    // O Host cola o código de retorno SFP|... opcional do Guest para fazer hole punch simultâneo em firewalls rígidos/CGNAT
    bool add_guest_punch_return(const PunchReturnCode& pr);

    // Adiciona explicitamente um encaminhamento extra de porta de jogo UDP/TCP durante a execução (ex.: Valheim 2456).
    // A porta também passa a ser aceita como destino de TCP/UDP vindo do outro PC (só portas anunciadas são aceitas).
    void add_dynamic_game_port(uint16_t port);

    void stop();

    bool               is_running() const { return running_.load(); }
    DirectTunnelStatus get_status() const;
    uint16_t           control_rpc_port() const { return ctrlRpcPort_.load(); }
    std::vector<std::string> active_virtual_peer_ips() const;

    static std::string virtual_ip_for_slot(uint8_t slot);

private:
    struct Impl;
    Impl*               impl_        = nullptr;
    std::atomic<bool>   running_{false};
    std::atomic<bool>   stopFlag_{false};
    std::atomic<uint16_t> ctrlRpcPort_{0};
    std::thread         worker_;
};

}  // namespace sf
