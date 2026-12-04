#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstdint>
#include <string>

namespace sf {

struct UpnpGatewayInfo {
    bool        found       = false;
    bool        mapped      = false;
    std::string gatewayName;
    std::string locationUrl;
    std::string host;
    uint16_t    httpPort    = 80;
    std::string controlPath;
    std::string serviceType;
    std::string externalIp;
    uint16_t    mappedPort  = 0;
};

struct NatProbeResult {
    bool            hasPublicIpv6     = false;
    std::string     publicIpv6;
    uint16_t        publicIpv6Port    = 0;

    bool            hasPublicIpv4     = false;
    std::string     publicIpv4;
    uint16_t        publicIpv4Port    = 0;
    bool            isIpv4ConeNat     = false;
    bool            routerBehindCgnat = false;

    std::string     localLanIpv4;
    UpnpGatewayInfo upnp;
    std::string     summary;
};

// Direct Internet P2P Invite (Host -> Remote Friend, ZERO Radmin / ZERO ZeroTier / ZERO paid server)
// Format: SF2|<v6 or ->|<v4 or ->|<v6Port>|<v4Port>|<lanIp or ->|<hexKey32>|<steamPort>|<photonPort>|<gamePort>|<offset>
struct DirectInvite {
    std::string hostIpv6;
    std::string hostIpv4;
    uint16_t    v6Port        = 47590;
    uint16_t    v4Port        = 47590;
    std::string hostLanIpv4;
    std::string sessionKeyHex;  // 32 lowercase hex chars = 128-bit cryptographic session key
    uint16_t    steamPort     = 47584;
    uint16_t    photonPort    = 5058;
    uint16_t    gamePort      = 0;
    int         accountOffset = 4;
};

// Optional 1-line return code from Guest -> Host for simultaneous UDP Hole Punching through strict firewalls/CGNAT
// Format: SFP|<v6 or ->|<v4 or ->|<v6Port>|<v4Port>|<lanIp or ->
struct PunchReturnCode {
    std::string guestIpv6;
    std::string guestIpv4;
    uint16_t    v6Port      = 0;
    uint16_t    v4Port      = 0;
    std::string guestLanIpv4;
};

class DirectNat {
public:
    static bool is_private_or_cgnat_ipv4(const std::string& ip);
    static bool is_cgnat_ipv4(const std::string& ip);
    static std::string detect_primary_lan_ipv4();
    static std::string detect_global_ipv6();
    static std::string generate_random_hex_key_128();

    // RFC 5389 STUN Binding probe using an ALREADY-BOUND UDP socket (preserves NAT pinhole mapping!)
    static bool stun_query_v4(SOCKET boundUdp4, const char* stunHost, uint16_t stunPort,
                              std::string& outIp, uint16_t& outPort, int timeoutMs = 1300);
    static bool stun_query_v6(SOCKET boundUdp6, const char* stunHost, uint16_t stunPort,
                              std::string& outIp, uint16_t& outPort, int timeoutMs = 1300);

    // UPnP IGD SSDP discovery + SOAP GetExternalIPAddress / AddPortMapping / DeletePortMapping
    static bool upnp_discover_and_map(const std::string& localLanIpv4,
                                      uint16_t internalUdpPort,
                                      uint16_t externalUdpPort,
                                      UpnpGatewayInfo& outInfo,
                                      bool createMapping = true);
    static bool upnp_delete_mapping(const UpnpGatewayInfo& info, uint16_t externalUdpPort);

    // Full probe on already-bound dual-stack sockets (or temporary sockets if INVALID_SOCKET)
    static NatProbeResult probe_network(SOCKET boundUdp6, uint16_t localV6Port,
                                        SOCKET boundUdp4, uint16_t localV4Port,
                                        bool tryUpnpMap = true);

    static std::string encode_direct_invite(const DirectInvite& inv);
    static bool        decode_direct_invite(const std::string& raw, DirectInvite& out);

    static std::string encode_punch_return(const PunchReturnCode& pr);
    static bool        decode_punch_return(const std::string& raw, PunchReturnCode& out);
};

}  // namespace sf
