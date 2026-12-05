#pragma once

// Lógica pura de endereços de socket usada por hooks_lan_socket.cpp (e validada pelos testes unitários).
// Trata IPv4 puro (sockaddr_in) e IPv6 com endereço IPv4 mapeado (::ffff:a.b.c.d), que é o que sockets
// DualMode do .NET/Mirror/KCP usam para falar com 127.0.0.1 e com a LAN.

#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstdint>
#include <cstring>

namespace sf::hook::logic {

struct Ipv4Endpoint {
    uint32_t ipNet   = 0;      // IPv4 na ordem de bytes de rede
    uint16_t portNet = 0;      // porta na ordem de bytes de rede
    int      family  = AF_INET;  // família do sockaddr original (AF_INET ou AF_INET6 mapeado)
};

inline bool is_v4_mapped_v6(const in6_addr& a) {
    for (int i = 0; i < 10; ++i) {
        if (a.s6_addr[i] != 0) return false;
    }
    return a.s6_addr[10] == 0xFF && a.s6_addr[11] == 0xFF;
}

// Extrai o IPv4 de um sockaddr_in ou de um sockaddr_in6 v4-mapeado. false para IPv6 "de verdade" ou tamanho inválido.
inline bool get_ipv4_endpoint(const sockaddr* sa, int len, Ipv4Endpoint& out) {
    if (!sa || len < static_cast<int>(sizeof(sockaddr_in))) return false;
    if (sa->sa_family == AF_INET) {
        const auto* sin = reinterpret_cast<const sockaddr_in*>(sa);
        out.ipNet   = sin->sin_addr.s_addr;
        out.portNet = sin->sin_port;
        out.family  = AF_INET;
        return true;
    }
    if (sa->sa_family == AF_INET6 && len >= static_cast<int>(sizeof(sockaddr_in6))) {
        const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(sa);
        if (!is_v4_mapped_v6(sin6->sin6_addr)) return false;
        std::memcpy(&out.ipNet, &sin6->sin6_addr.s6_addr[12], 4);
        out.portNet = sin6->sin6_port;
        out.family  = AF_INET6;
        return true;
    }
    return false;
}

// sockaddr_in6 com o endereço "::" (in6addr_any), usado por servidores DualMode que escutam em tudo
inline bool is_v6_unspecified(const sockaddr* sa, int len, uint16_t& outPortNet) {
    if (!sa || sa->sa_family != AF_INET6 || len < static_cast<int>(sizeof(sockaddr_in6))) return false;
    const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(sa);
    for (int i = 0; i < 16; ++i) {
        if (sin6->sin6_addr.s6_addr[i] != 0) return false;
    }
    outPortNet = sin6->sin6_port;
    return true;
}

// Monta um endereço IPv4 na família pedida (AF_INET -> sockaddr_in; AF_INET6 -> ::ffff:a.b.c.d). Retorna o tamanho.
inline int make_ipv4_endpoint(int family, uint32_t ipNet, uint16_t portNet, sockaddr_storage& out) {
    std::memset(&out, 0, sizeof(out));
    if (family == AF_INET6) {
        auto* sin6 = reinterpret_cast<sockaddr_in6*>(&out);
        sin6->sin6_family          = AF_INET6;
        sin6->sin6_port            = portNet;
        sin6->sin6_addr.s6_addr[10] = 0xFF;
        sin6->sin6_addr.s6_addr[11] = 0xFF;
        std::memcpy(&sin6->sin6_addr.s6_addr[12], &ipNet, 4);
        return static_cast<int>(sizeof(sockaddr_in6));
    }
    auto* sin = reinterpret_cast<sockaddr_in*>(&out);
    sin->sin_family      = AF_INET;
    sin->sin_port        = portNet;
    sin->sin_addr.s_addr = ipNet;
    return static_cast<int>(sizeof(sockaddr_in));
}

inline uint16_t port_net_to_host(uint16_t portNet) {
    return static_cast<uint16_t>(((portNet & 0xFFu) << 8) | ((portNet >> 8) & 0xFFu));
}

inline uint16_t port_host_to_net(uint16_t portHost) {
    return port_net_to_host(portHost);
}

// Porta de um sockaddr_in/sockaddr_in6 qualquer (mesmo offset nas duas famílias), 0 se desconhecida
inline uint16_t sockaddr_port_net(const sockaddr* sa, int len) {
    if (!sa) return 0;
    if (sa->sa_family == AF_INET && len >= static_cast<int>(sizeof(sockaddr_in))) {
        return reinterpret_cast<const sockaddr_in*>(sa)->sin_port;
    }
    if (sa->sa_family == AF_INET6 && len >= static_cast<int>(sizeof(sockaddr_in6))) {
        return reinterpret_cast<const sockaddr_in6*>(sa)->sin6_port;
    }
    return 0;
}

}  // namespace sf::hook::logic
