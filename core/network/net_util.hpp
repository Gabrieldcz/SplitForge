#pragma once

// Utilidades de rede compartilhadas pelo DirectNet (túnel e NAT) e pelo servidor Photon embutido.
// Tudo inline para não precisar mexer no CMake: leitura/escrita big-endian, sockets não bloqueantes,
// desligar o WSAECONNRESET de UDP e binds IPv4/dual-stack repetidos em vários lugares.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>

#include <cstdint>
#include <string>

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

namespace sf::net {

// ---------- Big-endian (ordem de rede) ----------

inline void wr16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[1] = static_cast<uint8_t>(v & 0xFFu);
}

inline void wr32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<uint8_t>(v & 0xFFu);
}

inline void wr64(uint8_t* p, uint64_t v) {
    wr32(p, static_cast<uint32_t>(v >> 32));
    wr32(p + 4, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}

inline uint16_t rd16(const uint8_t* p) {
    return static_cast<uint16_t>((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}

inline uint32_t rd32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

inline uint64_t rd64(const uint8_t* p) {
    return (uint64_t(rd32(p)) << 32) | uint64_t(rd32(p + 4));
}

// ---------- Opções de socket ----------

inline void set_nonblocking(SOCKET s, bool on = true) {
    u_long nb = on ? 1u : 0u;
    ioctlsocket(s, FIONBIO, &nb);
}

// Evita que erros ICMP de porta inalcançável do Windows (WSAECONNRESET 10054) derrubem sockets UDP compartilhados
inline void disable_udp_connreset(SOCKET s) {
    BOOL newBehavior = FALSE;
    DWORD bytesRet = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &newBehavior, sizeof(newBehavior), nullptr, 0, &bytesRet, nullptr, nullptr);
}

// Buffers maiores aguentam rajadas (ex.: o mundo do jogo chegando em vários datagramas de uma vez) sem o Windows
// descartar pacotes porque a thread do túnel ainda não leu os anteriores.
inline void set_socket_buffers(SOCKET s, int bytes) {
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&bytes), sizeof(bytes));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&bytes), sizeof(bytes));
}

inline void set_tcp_nodelay(SOCKET s) {
    BOOL nodelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
}

inline uint16_t local_port_of(SOCKET s) {
    sockaddr_storage actual{};
    int len = sizeof(actual);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&actual), &len) != 0) return 0;
    if (actual.ss_family == AF_INET6) return ntohs(reinterpret_cast<sockaddr_in6*>(&actual)->sin6_port);
    return ntohs(reinterpret_cast<sockaddr_in*>(&actual)->sin_port);
}

// ---------- Binds IPv4 ----------

struct UdpBindOptions {
    bool reuseAddr   = false;
    bool exclusive   = false;  // SO_EXCLUSIVEADDRUSE: ninguém mais pega a porta, nem com SO_REUSEADDR
    bool broadcast   = false;
    bool nonBlocking = true;
};

// Cria um socket UDP IPv4 com bind em bindIp:port (port 0 = efêmera). Devolve INVALID_SOCKET em falha e,
// se pedido, o código WSA do erro em *outWsaErr.
inline SOCKET bind_udp_v4(const std::string& bindIp, uint16_t port, const UdpBindOptions& opt,
                          uint16_t* outPort = nullptr, int* outWsaErr = nullptr) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        if (outWsaErr) *outWsaErr = WSAGetLastError();
        return INVALID_SOCKET;
    }
    if (opt.reuseAddr) {
        BOOL reuse = TRUE;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    } else if (opt.exclusive) {
        BOOL excl = TRUE;
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
    }
    if (opt.broadcast) {
        BOOL bcast = TRUE;
        setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
    }
    disable_udp_connreset(s);
    if (opt.nonBlocking) set_nonblocking(s);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(port);
    if (inet_pton(AF_INET, bindIp.c_str(), &addr.sin_addr) != 1) {
        if (outWsaErr) *outWsaErr = WSAEINVAL;
        closesocket(s);
        return INVALID_SOCKET;
    }
    if (bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (outWsaErr) *outWsaErr = WSAGetLastError();
        closesocket(s);
        return INVALID_SOCKET;
    }
    if (outPort) *outPort = local_port_of(s);
    return s;
}

inline SOCKET bind_tcp_listener_v4(const std::string& bindIp, uint16_t port, int backlog = 16,
                                   uint16_t* outPort = nullptr) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    BOOL reuse = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    set_nonblocking(s);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(port);
    if (inet_pton(AF_INET, bindIp.c_str(), &addr.sin_addr) != 1 ||
        bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 || listen(s, backlog) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    if (outPort) *outPort = local_port_of(s);
    return s;
}

// ---------- Bind dual-stack do túnel externo ----------

struct DualStackUdp {
    SOCKET   udp6   = INVALID_SOCKET;
    SOCKET   udp4   = INVALID_SOCKET;
    uint16_t port6  = 0;
    uint16_t port4  = 0;
    int      wsaErr = 0;  // Último erro WSA visto (para o log)
};

// Abre um socket UDP IPv6 (IPV6_V6ONLY=1) e um IPv4 na mesma porta (port 0 = efêmera; o IPv4 tenta a mesma do IPv6).
// Os sockets ficam BLOQUEANTES: a sondagem STUN roda neles antes de passarem para não bloqueantes.
inline DualStackUdp bind_dual_stack_udp(uint16_t port) {
    DualStackUdp r;
    r.udp6 = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (r.udp6 != INVALID_SOCKET) {
        DWORD v6only = 1;
        setsockopt(r.udp6, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof(v6only));
        disable_udp_connreset(r.udp6);
        sockaddr_in6 b6{};
        b6.sin6_family = AF_INET6;
        b6.sin6_port   = htons(port);
        if (bind(r.udp6, reinterpret_cast<const sockaddr*>(&b6), sizeof(b6)) == 0) {
            r.port6 = local_port_of(r.udp6);
        } else {
            r.wsaErr = WSAGetLastError();
            closesocket(r.udp6);
            r.udp6 = INVALID_SOCKET;
        }
    }

    r.udp4 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (r.udp4 != INVALID_SOCKET) {
        disable_udp_connreset(r.udp4);
        sockaddr_in b4{};
        b4.sin_family      = AF_INET;
        b4.sin_addr.s_addr = htonl(INADDR_ANY);
        b4.sin_port        = htons(port ? port : r.port6);
        bool ok = (bind(r.udp4, reinterpret_cast<const sockaddr*>(&b4), sizeof(b4)) == 0);
        if (!ok && port == 0 && r.port6 != 0) {
            // A porta efêmera do IPv6 pode estar ocupada no IPv4: aceita outra porta efêmera
            b4.sin_port = 0;
            ok = (bind(r.udp4, reinterpret_cast<const sockaddr*>(&b4), sizeof(b4)) == 0);
        }
        if (ok) {
            r.port4 = local_port_of(r.udp4);
        } else {
            r.wsaErr = WSAGetLastError();
            closesocket(r.udp4);
            r.udp4 = INVALID_SOCKET;
        }
    }
    return r;
}

// ---------- Classificação de endereços IPv4 (ordem de rede) ----------

// true para loopback, redes privadas RFC 1918, CGNAT/Tailscale 100.64/10, link-local e as faixas de VPN de jogo
// mais comuns (Radmin 26.x, Hamachi 25.x). Usado para recusar origens da internet pública.
inline bool is_local_or_vpn_ipv4(const in_addr& a) {
    const uint32_t ip = ntohl(a.s_addr);
    const uint32_t b0 = (ip >> 24) & 0xFFu;
    const uint32_t b1 = (ip >> 16) & 0xFFu;
    if (b0 == 127u || b0 == 10u || b0 == 26u || b0 == 25u) return true;
    if (b0 == 192u && b1 == 168u) return true;
    if (b0 == 172u && b1 >= 16u && b1 <= 31u) return true;
    if (b0 == 169u && b1 == 254u) return true;
    if (b0 == 100u && b1 >= 64u && b1 <= 127u) return true;
    return false;
}

}  // namespace sf::net
