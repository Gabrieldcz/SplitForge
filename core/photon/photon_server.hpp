#pragma once

#include "core/photon/photon_crypto.hpp"
#include "core/photon/photon_protocol.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace sf::photon {

struct PhotonServerConfig {
    uint16_t nameServerPort   = 5058;
    uint16_t masterServerPort = 5055;
    uint16_t gameServerPort   = 5056;
    bool     bindAltUdpPorts  = true;  // Also opportunistically listen on Photon alt UDP ports 27000/27001/27002
    bool     enableTcp        = true;  // Also listen on Photon TCP ports 4533 (Name) / 4530 (Master) / 4531 (Game)
    uint16_t tcpNamePort      = 4533;
    uint16_t tcpMasterPort    = 4530;
    uint16_t tcpGamePort      = 4531;
    std::string advertisedRemoteIpOverride;  // Optional explicit VPN/WAN IP; empty = auto-detect per client subnet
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
};

// Self-contained embedded Photon Realtime / PUN2 / Photon Voice UDP LoadBalancing server.
// Runs on a single lightweight background thread (zero CPU when idle via select/WSAPoll).
// Supports:
//  - Local split-screen players on 127.0.0.1 AND remote friends in another state via Radmin/Tailscale/ZeroTier/LAN
//  - Protocol18 (GpBinaryV18) and Protocol16 (GpBinaryV16) + InitV3 (0xF5) + Oakley768 DH/AES-256 encryption
//  - Zero Steam Web API validation (eliminates Photon ReturnCode 32755 for PEAK and all Photon Unity games)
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

    std::atomic<bool>  running_{false};
    std::atomic<bool>  stopReq_{false};
    PhotonServerConfig cfg_{};
    std::thread        worker_;
    mutable std::mutex statsMu_;
    PhotonServerStats  stats_{};
    Impl*              impl_ = nullptr;
};

}  // namespace sf::photon
