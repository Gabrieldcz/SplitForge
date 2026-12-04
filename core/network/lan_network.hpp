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
    int         accountOffset = 4;  // Evita colidir com os P1..P4 do Host (0..3)
};

class LanNetwork {
public:
    // Enumeração somente leitura dos adaptadores IPv4 ativos via GetAdaptersAddresses (nenhuma alteração no sistema)
    static std::vector<NetworkAdapterInfo> enumerate_ipv4_adapters();

    // Calcula o endereço de broadcast direcionado da sub-rede IPv4 a partir do ip e do tamanho do prefixo (função pura)
    static std::string compute_ipv4_broadcast(const std::string& ipv4, uint8_t prefixLength);

    // Valida uma string de endereço IPv4 já aparada (ex.: "26.15.80.12", "100.82.10.5", "192.168.0.255")
    static bool is_valid_ipv4(std::string_view ip);

    // Codifica / decodifica o código de convite de 1 clique do SplitForge: SF1|<host_ip>|<port>|<account_offset>
    static std::string encode_invite_code(const InviteCode& inv);
    static bool        decode_invite_code(std::string_view raw, InviteCode& out);

    // Monta a lista custom_broadcasts sem duplicatas juntando 127.0.0.1 + broadcasts de LAN/VPN + peers remotos
    static std::vector<std::string> build_broadcast_targets(
        const std::vector<std::string>& profileBroadcasts,
        const std::vector<std::string>& remotePeerIps,
        bool includeLocalSubnets,
        const std::vector<NetworkAdapterInfo>& adapters);
};

}  // namespace sf
