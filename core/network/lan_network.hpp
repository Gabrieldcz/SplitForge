#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sf {

struct NetworkAdapterInfo {
    std::string friendlyName;
    std::string ipv4;
    std::string broadcastIpv4;
    std::string kind;          // "Tailscale", "Radmin VPN", "ZeroTier", "Hamachi", "WireGuard", "LAN"
    bool        isVirtualLan = false;
};

struct InviteCode {
    std::string hostIp;
    uint16_t    port          = 47584;
    int         accountOffset = 4;  // Avoids colliding with Host's P1..P4 (0..3)
};

class LanNetwork {
public:
    // Read-only enumeration of active IPv4 adapters via GetAdaptersAddresses (zero system modifications)
    static std::vector<NetworkAdapterInfo> enumerate_ipv4_adapters();

    // Computes directed IPv4 subnet broadcast address from ip & prefix length (pure function)
    static std::string compute_ipv4_broadcast(const std::string& ipv4, uint8_t prefixLength);

    // Validates a trimmed IPv4 address string (e.g. "26.15.80.12", "100.82.10.5", "192.168.0.255")
    static bool is_valid_ipv4(std::string_view ip);

    // Encodes / decodes 1-click SplitForge invite code: SF1|<host_ip>|<port>|<account_offset>
    static std::string encode_invite_code(const InviteCode& inv);
    static bool        decode_invite_code(std::string_view raw, InviteCode& out);

    // Builds deduplicated custom_broadcasts list combining 127.0.0.1 + LAN/VPN broadcasts + remote peers
    static std::vector<std::string> build_broadcast_targets(
        const std::vector<std::string>& profileBroadcasts,
        const std::vector<std::string>& remotePeerIps,
        bool includeLocalSubnets,
        const std::vector<NetworkAdapterInfo>& adapters);
};

}  // namespace sf
