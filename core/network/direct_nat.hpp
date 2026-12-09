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

// Convite P2P direto pela internet (Host -> Amigo remoto, ZERO Radmin / ZERO ZeroTier / ZERO servidor pago)
// Formato (protocolo v3, com contador anti-replay; convites SF2 da versão anterior são recusados com mensagem clara):
// SF3|<v6 ou ->|<v4 ou ->|<v6Port>|<v4Port>|<lanIp ou ->|<hexKey32>|<steamPort>|<photonPort>|<gamePort>|<offset>
struct DirectInvite {
    std::string hostIpv6;
    std::string hostIpv4;
    uint16_t    v6Port        = 47590;
    uint16_t    v4Port        = 47590;
    std::string hostLanIpv4;
    std::string sessionKeyHex;  // 32 caracteres hex minúsculos = chave de sessão criptográfica de 128 bits
    uint16_t    steamPort     = 47584;
    uint16_t    photonPort    = 5058;
    uint16_t    gamePort      = 0;
    int         accountOffset = 4;
    uint16_t    lanPort       = 0;  // porta local do Host na LAN (0 = convite antigo, sem ela)
};

// Porta para tentar o Host pelo IP da LAN: a porta local do socket (a pública do STUN pode ter sido trocada pelo NAT
// e não existe na LAN). Convite antigo, sem ela: a pública, como antes.
inline uint16_t direct_invite_lan_port(const DirectInvite& inv) {
    if (inv.lanPort != 0) return inv.lanPort;
    return inv.v6Port ? inv.v6Port : inv.v4Port;
}

// Código de retorno opcional de 1 linha do Convidado -> Host para UDP Hole Punching simultâneo através de firewalls/CGNAT restritos
// Formato: SFP|<v6 ou ->|<v4 ou ->|<v6Port>|<v4Port>|<lanIp ou ->
struct PunchReturnCode {
    std::string guestIpv6;
    std::string guestIpv4;
    uint16_t    v6Port      = 0;
    uint16_t    v4Port      = 0;
    std::string guestLanIpv4;
    uint16_t    lanPort     = 0;  // porta local do Convidado na LAN (0 = código antigo, sem ela)
};

// Porta para o Host tentar o Convidado pelo IP da LAN
inline uint16_t punch_return_lan_port(const PunchReturnCode& pr) {
    if (pr.lanPort != 0) return pr.lanPort;  // a pública do STUN pode ter sido trocada pelo NAT
    return pr.v4Port ? pr.v4Port : pr.v6Port;
}

class DirectNat {
public:
    static bool is_private_or_cgnat_ipv4(const std::string& ip);
    static bool is_cgnat_ipv4(const std::string& ip);
    static std::string detect_primary_lan_ipv4();
    static std::string detect_global_ipv6();
    static std::string generate_random_hex_key_128();

    // Sondagem STUN Binding da RFC 5389 usando um socket UDP JÁ VINCULADO (preserva o mapeamento do furo no NAT!)
    static bool stun_query_v4(SOCKET boundUdp4, const char* stunHost, uint16_t stunPort,
                              std::string& outIp, uint16_t& outPort, int timeoutMs = 1300);
    static bool stun_query_v6(SOCKET boundUdp6, const char* stunHost, uint16_t stunPort,
                              std::string& outIp, uint16_t& outPort, int timeoutMs = 1300);

    // Descoberta UPnP IGD via SSDP + SOAP GetExternalIPAddress / AddPortMapping / DeletePortMapping
    static bool upnp_discover_and_map(const std::string& localLanIpv4,
                                      uint16_t internalUdpPort,
                                      uint16_t externalUdpPort,
                                      UpnpGatewayInfo& outInfo,
                                      bool createMapping = true);
    // Cria/renova o mapeamento UDP num roteador já descoberto (sem refazer o SSDP). timeoutMs = orçamento total da requisição.
    static bool upnp_add_mapping(const UpnpGatewayInfo& info, const std::string& localLanIpv4,
                                 uint16_t internalUdpPort, uint16_t externalUdpPort,
                                 int leaseSeconds = 3600, int timeoutMs = 1500);
    static bool upnp_delete_mapping(const UpnpGatewayInfo& info, uint16_t externalUdpPort, int timeoutMs = 1500);

    // Sondagem completa nos sockets dual-stack já vinculados (ou em sockets temporários se INVALID_SOCKET)
    static NatProbeResult probe_network(SOCKET boundUdp6, uint16_t localV6Port,
                                        SOCKET boundUdp4, uint16_t localV4Port,
                                        bool tryUpnpMap = true);

    static std::string encode_direct_invite(const DirectInvite& inv);
    static bool        decode_direct_invite(const std::string& raw, DirectInvite& out);
    // Igual à de cima, mas explica em português por que o convite foi recusado (ex.: convite SF2 de versão antiga)
    static bool        decode_direct_invite(const std::string& raw, DirectInvite& out, std::string* outErr);

    static std::string encode_punch_return(const PunchReturnCode& pr);
    static bool        decode_punch_return(const std::string& raw, PunchReturnCode& out);
};

}  // namespace sf
