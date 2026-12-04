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
    uint16_t    tunnelPort             = 47590;  // Single encrypted UDP port (0 = ephemeral for tests)
    uint16_t    steamPort              = 47584;  // Local Steam LAN discovery UDP port
    uint16_t    photonNamePort         = 5058;   // Local Photon NameServer UDP port
    uint16_t    photonMasterPort       = 5055;   // Local Photon MasterServer UDP port
    uint16_t    photonGamePort         = 5056;   // Local Photon GameServer UDP port
    uint16_t    photonTcpNamePort      = 4533;
    uint16_t    photonTcpMasterPort    = 4530;
    uint16_t    photonTcpGamePort      = 4531;
    uint16_t    gamePort               = 0;      // Optional direct LAN game port (e.g. 2456 for Valheim)
    int         inviteOffset           = 4;
    bool        probeExternalNat       = true;   // Set false for fast loopback-only unit tests
    bool        tryUpnpMap             = true;
    bool        deliverLocalBroadcast  = true;   // Also send to 255.255.255.255 for multi-instance hosts
    bool        bindLocalhostGameProxy = true;   // On Guest: also bind 127.0.0.1:<gamePort> for unhooked games
    std::string sessionKeyHex;                   // Empty on Host = auto-generate 128-bit random key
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
    bool                           connected        = false;  // Guest: connected to Host; Host: >=1 guest connected
    uint16_t                       boundV6Port      = 0;
    uint16_t                       boundV4Port      = 0;
    uint16_t                       ctrlRpcPort      = 0;      // Localhost UDP port for HookFlag_LanSocketBridge TCP/UDP RPC
    uint8_t                        localSlot        = 0;      // 1 on Host, 2..9 on Guest once connected
    int                            rttMs            = -1;
    uint64_t                       encryptedTxPkts  = 0;
    uint64_t                       encryptedRxPkts  = 0;
    uint64_t                       droppedAuthPkts  = 0;
    uint64_t                       udpRelayed       = 0;
    uint64_t                       tcpStreamsOpened = 0;
    uint64_t                       tcpBytesRelayed  = 0;
    std::string                    activeTransport;           // "IPv6 Direto", "IPv4 Direto", "LAN Direta"
    std::string                    inviteCode;                // Host: SF2|...
    std::string                    punchReturnCode;           // Guest: SFP|... (for optional 2-way hole punch)
    NatProbeResult                 natProbe;
    std::vector<DirectPeerSummary> peers;
};

// Wire-level crypto helper exposed for isolated unit tests (AES-256-CBC random IV + Encrypt-then-MAC HMAC-SHA256)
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

    // Host PC becomes the direct encrypted P2P server (zero Radmin, zero ZeroTier, zero paid server)
    bool start_host(const DirectTunnelConfig& cfg, std::string* outErr = nullptr);

    // Guest PC connects directly to Host using the SF2|... invite code
    bool start_guest(const DirectInvite& invite, const DirectTunnelConfig& localCfg, std::string* outErr = nullptr);

    // Host pastes Guest's optional SFP|... return code to simultaneously hole-punch strict firewalls/CGNAT
    bool add_guest_punch_return(const PunchReturnCode& pr);

    // Explicitly add an extra UDP/TCP game port forward while running (e.g. Valheim 2456)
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
