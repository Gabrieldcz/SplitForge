#include <winsock2.h>
#include <ws2tcpip.h>

#include "hook/hook_state.hpp"
#include "hook/hook_logic.hpp"
#include "hook/socket_logic.hpp"

#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace sf::hook {

namespace {

using BindFn        = int(WSAAPI*)(SOCKET, const sockaddr*, int);
using ConnectFn     = int(WSAAPI*)(SOCKET, const sockaddr*, int);
using WsaConnectFn  = int(WSAAPI*)(SOCKET, const sockaddr*, int, LPWSABUF, LPWSABUF, LPQOS, LPQOS);
using SendToFn      = int(WSAAPI*)(SOCKET, const char*, int, int, const sockaddr*, int);
using WsaSendToFn   = int(WSAAPI*)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD, const sockaddr*, int, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
using RecvFromFn    = int(WSAAPI*)(SOCKET, char*, int, int, sockaddr*, int*);
using SocketFn      = SOCKET(WSAAPI*)(int, int, int);
using CloseSocketFn = int(WSAAPI*)(SOCKET);
using GetSockOptFn    = int(WSAAPI*)(SOCKET, int, int, char*, int*);
using SetSockOptFn    = int(WSAAPI*)(SOCKET, int, int, const char*, int);
using GetSockNameFn   = int(WSAAPI*)(SOCKET, sockaddr*, int*);
using GetHostNameFn   = int(WSAAPI*)(char*, int);
using WsaGetLastErrFn = int(WSAAPI*)();
using WsaSetLastErrFn = void(WSAAPI*)(int);

BindFn          g_origBind         = nullptr;
ConnectFn       g_origConnect      = nullptr;
WsaConnectFn    g_origWsaConnect   = nullptr;
SendToFn        g_origSendTo       = nullptr;
WsaSendToFn     g_origWsaSendTo    = nullptr;
GetHostNameFn   g_origGetHostName  = nullptr;
RecvFromFn      g_fnRecvFrom       = nullptr;
SocketFn        g_fnSocket         = nullptr;
CloseSocketFn   g_fnCloseSocket    = nullptr;
GetSockOptFn    g_fnGetSockOpt     = nullptr;
SetSockOptFn    g_fnSetSockOpt     = nullptr;
GetSockNameFn   g_fnGetSockName    = nullptr;
WsaGetLastErrFn g_fnWsaGetLastErr  = nullptr;
WsaSetLastErrFn g_fnWsaSetLastErr  = nullptr;

TlsSlot               g_lanTls{};
std::atomic<int>      g_lanLogCount{0};
std::atomic<uint32_t> g_rpcSeq{1};

// Verifica se ipNet está dentro da sub-rede virtual de pares do SplitForge DirectNet 127.10.0.1..127.10.0.31
uint8_t extract_direct_virtual_slot(uint32_t ipNet) {
    const uint8_t b0 = static_cast<uint8_t>(ipNet & 0xFFu);
    const uint8_t b1 = static_cast<uint8_t>((ipNet >> 8) & 0xFFu);
    const uint8_t b2 = static_cast<uint8_t>((ipNet >> 16) & 0xFFu);
    const uint8_t b3 = static_cast<uint8_t>((ipNet >> 24) & 0xFFu);
    if (b0 == 127u && b1 == 10u && b2 == 0u && b3 >= 1u && b3 <= 31u) {
        return b3;
    }
    return 0;
}

bool query_direct_tcp_relay_port(uint8_t targetSlot, uint16_t targetPortHost, uint16_t& outRelayPortHost) {
    const uint16_t ctrlPort = state().cfg.directTunnelCtrlPort;
    if (ctrlPort == 0 || targetSlot == 0 || targetPortHost == 0) return false;
    if (!g_fnSocket || !g_origSendTo || !g_fnRecvFrom || !g_fnCloseSocket || !g_fnSetSockOpt) return false;

    const int savedErr = g_fnWsaGetLastErr ? g_fnWsaGetLastErr() : 0;
    SOCKET s = g_fnSocket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        if (g_fnWsaSetLastErr) g_fnWsaSetLastErr(savedErr);
        return false;
    }

    DWORD toMs = 300;
    g_fnSetSockOpt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&toMs), sizeof(toMs));

    const uint32_t reqId = g_rpcSeq.fetch_add(1);
    uint8_t req[12]{};
    // Mágico "SFCP" = 0x53464350 big-endian
    req[0] = 0x53; req[1] = 0x46; req[2] = 0x43; req[3] = 0x50;
    req[4] = 1;  // op = TCP_MAP
    req[5] = targetSlot;
    req[6] = static_cast<uint8_t>((targetPortHost >> 8) & 0xFFu);
    req[7] = static_cast<uint8_t>(targetPortHost & 0xFFu);
    req[8]  = static_cast<uint8_t>((reqId >> 24) & 0xFFu);
    req[9]  = static_cast<uint8_t>((reqId >> 16) & 0xFFu);
    req[10] = static_cast<uint8_t>((reqId >> 8) & 0xFFu);
    req[11] = static_cast<uint8_t>(reqId & 0xFFu);

    sockaddr_in ctrlAddr{};
    ctrlAddr.sin_family      = AF_INET;
    ctrlAddr.sin_addr.s_addr = 0x0100007Fu;  // 127.0.0.1
    ctrlAddr.sin_port        = static_cast<u_short>(((ctrlPort & 0xFFu) << 8) | ((ctrlPort >> 8) & 0xFFu));

    bool ok = false;
    if (g_origSendTo(s, reinterpret_cast<const char*>(req), sizeof(req), 0,
                     reinterpret_cast<const sockaddr*>(&ctrlAddr), sizeof(ctrlAddr)) == sizeof(req)) {
        uint8_t resp[32]{};
        const int n = g_fnRecvFrom(s, reinterpret_cast<char*>(resp), sizeof(resp), 0, nullptr, nullptr);
        if (n >= 12 && resp[0] == 0x53 && resp[1] == 0x46 && resp[2] == 0x43 && resp[3] == 0x52 && resp[4] == 1) {
            const uint32_t gotId = (uint32_t(resp[8]) << 24) | (uint32_t(resp[9]) << 16) |
                                   (uint32_t(resp[10]) << 8) | uint32_t(resp[11]);
            const uint16_t relayPort = static_cast<uint16_t>((uint16_t(resp[6]) << 8) | uint16_t(resp[7]));
            if (gotId == reqId && relayPort != 0) {
                outRelayPortHost = relayPort;
                ok = true;
            }
        }
    }

    g_fnCloseSocket(s);
    if (g_fnWsaSetLastErr) g_fnWsaSetLastErr(savedErr);
    return ok;
}

bool maybe_rewrite_direct_tcp_target(const sockaddr* name, int namelen, sockaddr_storage& outRedirected, int& outLen) {
    if (!is_active() || !has_flag(sf::HookFlag_LanSocketBridge)) return false;
    if (state().cfg.directTunnelCtrlPort == 0) return false;
    // Aceita sockaddr_in e sockaddr_in6 v4-mapeado (::ffff:127.10.0.x de sockets DualMode)
    logic::Ipv4Endpoint ep{};
    if (!logic::get_ipv4_endpoint(name, namelen, ep)) return false;

    const uint8_t slot = extract_direct_virtual_slot(ep.ipNet);
    if (slot == 0 || ep.portNet == 0) return false;

    const uint16_t targetPort = logic::port_net_to_host(ep.portNet);
    TlsReentryGuard guard(g_lanTls);
    if (!guard.entered) return false;

    uint16_t relayPort = 0;
    if (!query_direct_tcp_relay_port(slot, targetPort, relayPort)) return false;

    if (ep.family == AF_INET) {
        // Mantém o resto do sockaddr_in original (como antes), trocando só IP e porta
        std::memset(&outRedirected, 0, sizeof(outRedirected));
        std::memcpy(&outRedirected, name, sizeof(sockaddr_in));
        auto* sin = reinterpret_cast<sockaddr_in*>(&outRedirected);
        sin->sin_addr.s_addr = 0x0100007Fu;  // 127.0.0.1
        sin->sin_port        = logic::port_host_to_net(relayPort);
        outLen = static_cast<int>(sizeof(sockaddr_in));
    } else {
        outLen = logic::make_ipv4_endpoint(AF_INET6, 0x0100007Fu, logic::port_host_to_net(relayPort), outRedirected);
    }

    if (state().sharedCfg) {
        InterlockedIncrement(&state().sharedCfg->directTunnelRelays);
    }
    if (g_lanLogCount.fetch_add(1) < 12) {
        hook_log("DirectNet TCP proxy: redirected 127.10.0.%u:%u -> 127.0.0.1:%u cleanly (%s).",
                 static_cast<unsigned>(slot), static_cast<unsigned>(targetPort), static_cast<unsigned>(relayPort),
                 ep.family == AF_INET6 ? "v4-mapped IPv6" : "IPv4");
    }
    return true;
}

bool is_lan_broadcast_or_multicast_ipv4(uint32_t ipNet) {
    const uint32_t ip = ((ipNet & 0x000000FFu) << 24) |
                        ((ipNet & 0x0000FF00u) << 8)  |
                        ((ipNet & 0x00FF0000u) >> 8)  |
                        ((ipNet & 0xFF000000u) >> 24);
    if (ip == 0xFFFFFFFFu) return true;                       // 255.255.255.255 broadcast global da LAN
    if ((ip & 0xF0000000u) == 0xE0000000u) return true;       // 224.0.0.0/4 multicast da LAN (Unreal Beacon / mDNS / Unity)
    if ((ip & 0xFFu) == 0xFFu) {
        // Broadcasts direcionados a sub-redes privadas/VPN: 10.x.x.255, 172.16-31.x.255, 192.168.x.255, 26.x.x.255 (Radmin), 100.64-127.x.255 (Tailscale)
        const uint32_t b0 = (ip >> 24) & 0xFFu;
        const uint32_t b1 = (ip >> 16) & 0xFFu;
        if (b0 == 10u || b0 == 26u || b0 == 25u) return true;
        if (b0 == 192u && b1 == 168u) return true;
        if (b0 == 172u && b1 >= 16u && b1 <= 31u) return true;
        if (b0 == 100u && b1 >= 64u && b1 <= 127u) return true;
    }
    return false;
}

bool is_steam_emu_port(uint16_t portHost) {
    // O emulador Steam gbe_fork / Goldberg faz bind de UDP+TCP de propósito SEM SO_REUSEADDR a partir de listen_port
    // e depende do WSAEADDRINUSE (10048) para mover cada instância/SteamGameServer para sua própria porta exclusiva
    // (47584, 47585, 47586, ...). Forçar SO_REUSEADDR nessas portas empilha P1+P2+GameServer na 47584 e quebra
    // a entrega P2P por UDP do ISteamNetworking (ex.: loop infinito do ConnectAttempt do Photon Bolt no Sons Of The Forest)!
    if (portHost >= 47584u && portHost <= 47615u) return true;
    const uint16_t cfgBase = state().cfg.steamListenPort;
    if (cfgBase != 0 && portHost >= cfgBase && portHost <= static_cast<uint16_t>(std::min<uint32_t>(65535u, cfgBase + 31u))) {
        return true;
    }
    return false;
}

bool is_shared_steam_or_photon_port(uint16_t portHost) {
    return is_steam_emu_port(portHost) ||
           portHost == 5055u || portHost == 5056u || portHost == 5058u ||
           portHost == 4530u || portHost == 4531u || portHost == 4533u ||
           (portHost >= 27000u && portHost <= 27002u);
}

// Portas de infraestrutura do sistema/SO e faixas conhecidas de portas sequenciais unicast de servidor/cliente de jogo
// em que forçar SO_REUSEADDR quebraria serviços do SO ou faria P1+P2 roubarem pacotes UDP unicast um do outro
bool is_system_or_exclusive_udp_port(uint16_t portHost) {
    if (portHost < 1024u) return true;
    if (portHost == 1900u || portHost == 3478u || portHost == 5353u || portHost == 5355u || portHost == 19302u) {
        return true;  // SSDP/UPnP, STUN, mDNS, LLMNR
    }
    if (portHost >= 2456u && portHost <= 2458u) return true;    // Servidor/P2P do Valheim
    if (portHost >= 7777u && portHost <= 7787u) return true;    // Porta de jogo da Unreal Engine (o LAN Beacon usa 14001/15000)
    if (portHost == 8766u || portHost == 9700u) return true;    // SOTF / Bolt / Steam Query
    if (portHost >= 27005u && portHost <= 27050u) return true;  // Source/Valve +clientport e servidor/consulta de jogo
    return false;
}

bool is_system_broadcast_port(uint16_t portHost) {
    return portHost < 1024u || portHost == 1900u || portHost == 5353u || portHost == 5355u;
}

bool is_caller_steam_emu_module(void* returnAddress) {
    if (!returnAddress) return false;
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(returnAddress), &mod) || !mod) {
        return false;
    }
    wchar_t modPath[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(mod, modPath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    const wchar_t* base = wcsrchr(modPath, L'\\');
    base = base ? (base + 1) : modPath;
    return _wcsicmp(base, L"steamclient64.dll") == 0 ||
           _wcsicmp(base, L"steamclient.dll") == 0 ||
           _wcsicmp(base, L"steam_api64.dll") == 0 ||
           _wcsicmp(base, L"steam_api.dll") == 0;
}

// Espelha um broadcast/multicast de descoberta LAN. origDst pode ser sockaddr_in ou sockaddr_in6 v4-mapeado:
// os destinos espelhados são montados na MESMA família do original (o socket só aceita a família dele).
void mirror_udp_broadcast(SOCKET s, const char* buf, int len, int flags, const logic::Ipv4Endpoint& origDst) {
    if (!g_origSendTo || !buf || len <= 0) return;

    const uint16_t portHost = logic::port_net_to_host(origDst.portNet);
    if (is_system_broadcast_port(portHost) || is_caller_os_or_driver_module()) return;

    const int savedWsaErr = g_fnWsaGetLastErr ? g_fnWsaGetLastErr() : 0;
    const auto& cfg = state().cfg;
    const bool isSteamPort  = is_steam_emu_port(portHost);
    const uint32_t peerCount = std::min<uint32_t>(cfg.lanRelayPeerCount, static_cast<uint32_t>(sf::kMaxLanRelayPeers));

    // O gbe_fork já faz a descoberta local por custom_broadcasts.txt (127.0.0.1) e pela sua faixa de portas;
    // só espelha broadcasts do emulador Steam para pares remotos de VPN / DirectNet (evita descoberta duplicada em 127.0.0.1).
    if (isSteamPort && peerCount == 0) {
        if (g_fnWsaSetLastErr) g_fnWsaSetLastErr(savedWsaErr);
        return;
    }

    sockaddr_storage dst{};
    // 1. Para jogos de LAN direta (portas fora do emulador Steam), espelha para 127.0.0.1:<port> (e 127.0.0.2..N com VirtualLoopbackIp)
    if (!isSteamPort) {
        const uint32_t maxLocalSlots = has_flag(sf::HookFlag_VirtualLoopbackIp)
                                           ? std::clamp<uint32_t>(cfg.playerCount, 1u, 16u)
                                           : 1u;
        for (uint32_t slot = 1u; slot <= maxLocalSlots; ++slot) {
            const uint32_t localIpNet = (slot << 24) | 0x0000007Fu;  // 127.0.0.<slot> na ordem de bytes de rede (x64 LE)
            const int dstLen = logic::make_ipv4_endpoint(origDst.family, localIpNet, origDst.portNet, dst);
            g_origSendTo(s, buf, len, flags, reinterpret_cast<const sockaddr*>(&dst), dstLen);
        }
    }

    // 2. Espelha para cada IP de VPN/DirectNet de amigo remoto configurado, para amigos em outros estados verem o lobby LAN do host!
    for (uint32_t i = 0; i < peerCount; ++i) {
        const uint32_t peerIpNet = cfg.lanRelayPeerIpsNet[i];
        if (peerIpNet == 0 || peerIpNet == 0x0100007Fu || peerIpNet == origDst.ipNet) continue;
        const int dstLen = logic::make_ipv4_endpoint(origDst.family, peerIpNet, origDst.portNet, dst);
        g_origSendTo(s, buf, len, flags, reinterpret_cast<const sockaddr*>(&dst), dstLen);
    }

    if (state().sharedCfg) {
        InterlockedIncrement(&state().sharedCfg->lanBroadcastRelays);
    }
    if (g_lanLogCount.fetch_add(1) < 8) {
        hook_log("LAN Broadcast Bridge mirrored %dB UDP discovery packet on port %u (%s + %u remote peers%s).",
                 len, static_cast<unsigned>(portHost), isSteamPort ? "steam-remote-only" : "local", peerCount,
                 origDst.family == AF_INET6 ? ", v4-mapped IPv6" : "");
    }

    if (g_fnWsaSetLastErr) g_fnWsaSetLastErr(savedWsaErr);
}

// Sockets que já passaram pelo bind (pelo jogo ou pelo SplitForge): o sendto/connect não precisa mais chamar
// getsockname neles. Conjunto pequeno com substituição em anel, limpo no closesocket.
SRWLOCK                        g_boundLock = SRWLOCK_INIT;
logic::SmallHandleSet<128>     g_boundSockets{};

bool is_socket_known_bound(SOCKET s) {
    AcquireSRWLockShared(&g_boundLock);
    const bool found = g_boundSockets.contains(static_cast<uintptr_t>(s));
    ReleaseSRWLockShared(&g_boundLock);
    return found;
}

void mark_socket_bound(SOCKET s) {
    AcquireSRWLockExclusive(&g_boundLock);
    g_boundSockets.insert(static_cast<uintptr_t>(s));
    ReleaseSRWLockExclusive(&g_boundLock);
}

void forget_socket(SOCKET s) {
    AcquireSRWLockExclusive(&g_boundLock);
    g_boundSockets.erase(static_cast<uintptr_t>(s));
    ReleaseSRWLockExclusive(&g_boundLock);
}

// Garante que um socket cliente sem bind mirando 127.0.0.1 associe seu IP de origem ao loopback exclusivo deste jogador
// (127.0.0.2 / 127.0.0.3 / 127.0.0.4) para que servidores host nunca expulsem o P2+ como cliente 127.0.0.1 duplicado!
// Funciona também em sockets DualMode (IPv6 com destino ::ffff:127.0.0.x): o bind usa ::ffff:127.0.0.(P+1).
void ensure_virtual_loopback_source_bind(SOCKET s, const sockaddr* dst, int dstLen) {
    if (!is_active() || !has_flag(sf::HookFlag_VirtualLoopbackIp) || !g_origBind || !g_fnGetSockName) return;
    const uint32_t vip = state().cfg.virtualLoopbackIpNet;
    if (vip == 0 || vip == 0x0100007Fu) return;

    logic::Ipv4Endpoint ep{};
    if (!logic::get_ipv4_endpoint(dst, dstLen, ep)) return;
    // Só faz bind do loopback de origem exclusivo ao falar com o host local (127.0.0.1..127.0.0.31), nunca com WAN externa/DirectNet 127.10.x.x
    const uint8_t b0 = static_cast<uint8_t>(ep.ipNet & 0xFFu);
    const uint8_t b1 = static_cast<uint8_t>((ep.ipNet >> 8) & 0xFFu);
    if (b0 != 127u || b1 != 0u) return;

    // Já tratado antes (bind feito uma vez por socket): nada de getsockname a cada sendto
    if (is_socket_known_bound(s)) return;

    const int savedErr = g_fnWsaGetLastErr ? g_fnWsaGetLastErr() : 0;
    sockaddr_storage cur{};
    int curLen = sizeof(cur);
    const bool alreadyBound = (g_fnGetSockName(s, reinterpret_cast<sockaddr*>(&cur), &curLen) == 0 &&
                               logic::sockaddr_port_net(reinterpret_cast<const sockaddr*>(&cur), curLen) != 0);
    if (!alreadyBound) {
        sockaddr_storage localBind{};
        const int bindLen = logic::make_ipv4_endpoint(ep.family, vip, 0, localBind);
        if (g_origBind(s, reinterpret_cast<const sockaddr*>(&localBind), bindLen) == 0) {
            if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->virtualIpBinds);
        }
    }
    // Com ou sem sucesso, este socket não precisa ser conferido de novo
    mark_socket_bound(s);
    if (g_fnWsaSetLastErr) g_fnWsaSetLastErr(savedErr);
}

int WSAAPI Detour_bind(SOCKET s, const sockaddr* name, int namelen) {
    if (!g_origBind) return SOCKET_ERROR;
    if (is_active() && name) {
        logic::Ipv4Endpoint ep{};
        const bool hasV4 = logic::get_ipv4_endpoint(name, namelen, ep);
        uint16_t v6AnyPortNet = 0;
        const bool isV6Any = !hasV4 && logic::is_v6_unspecified(name, namelen, v6AnyPortNet);

        if (hasV4 || isV6Any) {
            const uint16_t portNet  = hasV4 ? ep.portNet : v6AnyPortNet;
            const uint16_t portHost = logic::port_net_to_host(portNet);
            const bool isAnyAddr    = isV6Any || ep.ipNet == INADDR_ANY;
            const bool isOsCaller   = is_caller_os_or_driver_module();
            const bool isSteamEmu   = is_caller_steam_emu_module(__builtin_return_address(0));

            // Só injeta SO_REUSEADDR em sockets UDP de descoberta LAN de jogo, curinga (INADDR_ANY / :: / ::ffff:0.0.0.0) e não exclusivos;
            // nunca mexe em sockets do SO/driver, do emulador Steam/Photon, binds unicast explícitos ou portas sequenciais de servidor!
            if (has_flag(sf::HookFlag_LanSocketBridge) && portNet != 0 && isAnyAddr &&
                !isOsCaller && !isSteamEmu &&
                !is_shared_steam_or_photon_port(portHost) &&
                !is_system_or_exclusive_udp_port(portHost) &&
                g_fnGetSockOpt && g_fnSetSockOpt) {
                int sockType = 0;
                int optLen = sizeof(sockType);
                if (g_fnGetSockOpt(s, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&sockType), &optLen) == 0 &&
                    sockType == SOCK_DGRAM) {
                    const int savedErr = g_fnWsaGetLastErr ? g_fnWsaGetLastErr() : 0;
                    BOOL reuse = TRUE;
                    if (g_fnSetSockOpt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse)) == 0) {
                        if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->lanReuseAddrFixes);
                    }
                    BOOL mcastLoop = TRUE;
                    if (name->sa_family == AF_INET6) {
                        DWORD loop6 = 1;
                        g_fnSetSockOpt(s, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, reinterpret_cast<const char*>(&loop6), sizeof(loop6));
                    }
                    g_fnSetSockOpt(s, IPPROTO_IP, IP_MULTICAST_LOOP, reinterpret_cast<const char*>(&mcastLoop), sizeof(mcastLoop));
                    if (g_fnWsaSetLastErr) g_fnWsaSetLastErr(savedErr);
                }
            }

            // ForceBindIP nativo: reescreve INADDR_ANY / 127.0.0.1 (ou ::ffff:0.0.0.0 / ::ffff:127.0.0.1) para o endereço
            // dedicado 127.0.0.(P+1) deste jogador, na mesma família do bind original. "::" puro NÃO é reescrito
            // (perderia o IPv6 do socket DualMode). Nunca reescreve sockets do SO/driver, do emulador Steam ou do Photon.
            if (hasV4 && has_flag(sf::HookFlag_VirtualLoopbackIp) && !isOsCaller && !isSteamEmu) {
                const uint32_t vip = state().cfg.virtualLoopbackIpNet;
                // 0.0.0.0:0 é o bind implícito de clientes (UdpClient() do .NET/Unity, ConnectEx): preso ao loopback,
                // esse socket não alcançaria mais a internet (Photon Cloud, Epic, HTTP). Só servidores (porta fixa)
                // vão para o IP dedicado; 127.0.0.1 continua loopback de qualquer jeito.
                const bool isAnyOrLoop1 = (ep.ipNet == 0 && portHost != 0) || ep.ipNet == 0x0100007Fu;
                if (vip != 0 && vip != 0x0100007Fu && isAnyOrLoop1 && !is_shared_steam_or_photon_port(portHost)) {
                    sockaddr_storage rewritten{};
                    int rewrittenLen = 0;
                    if (ep.family == AF_INET) {
                        std::memcpy(&rewritten, name, sizeof(sockaddr_in));
                        reinterpret_cast<sockaddr_in*>(&rewritten)->sin_addr.s_addr = vip;
                        rewrittenLen = static_cast<int>(sizeof(sockaddr_in));
                    } else {
                        rewrittenLen = logic::make_ipv4_endpoint(AF_INET6, vip, ep.portNet, rewritten);
                    }
                    const int rc = g_origBind(s, reinterpret_cast<const sockaddr*>(&rewritten), rewrittenLen);
                    if (rc == 0) {
                        mark_socket_bound(s);
                        if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->virtualIpBinds);
                        if (g_lanLogCount.fetch_add(1) < 12) {
                            hook_log("Virtual Loopback IP bound port %u -> 127.0.0.%u cleanly%s.",
                                     static_cast<unsigned>(portHost),
                                     static_cast<unsigned>((vip >> 24) & 0xFFu),
                                     ep.family == AF_INET6 ? " (v4-mapped IPv6)" : "");
                        }
                        return 0;
                    }
                }
            }
        }
    }
    const int rc = g_origBind(s, name, namelen);
    if (rc == 0) mark_socket_bound(s);
    return rc;
}

int WSAAPI Detour_sendto(SOCKET s, const char* buf, int len, int flags, const sockaddr* to, int tolen) {
    if (!g_origSendTo) return SOCKET_ERROR;
    ensure_virtual_loopback_source_bind(s, to, tolen);
    const int rc = g_origSendTo(s, buf, len, flags, to, tolen);
    if (is_active() && has_flag(sf::HookFlag_LanSocketBridge) && to && buf && len > 0) {
        logic::Ipv4Endpoint ep{};
        if (logic::get_ipv4_endpoint(to, tolen, ep) && ep.portNet != 0 && is_lan_broadcast_or_multicast_ipv4(ep.ipNet)) {
            TlsReentryGuard guard(g_lanTls);
            if (guard.entered) {
                mirror_udp_broadcast(s, buf, len, flags, ep);
            }
        }
    }
    return rc;
}

int WSAAPI Detour_WSASendTo(SOCKET s, LPWSABUF lpBuffers, DWORD dwBufferCount, LPDWORD lpNumberOfBytesSent,
                            DWORD dwFlags, const sockaddr* lpTo, int iTolen,
                            LPWSAOVERLAPPED lpOverlapped, LPWSAOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine) {
    if (!g_origWsaSendTo) return SOCKET_ERROR;
    ensure_virtual_loopback_source_bind(s, lpTo, iTolen);
    const int rc = g_origWsaSendTo(s, lpBuffers, dwBufferCount, lpNumberOfBytesSent, dwFlags,
                                   lpTo, iTolen, lpOverlapped, lpCompletionRoutine);
    if (is_active() && has_flag(sf::HookFlag_LanSocketBridge) && lpTo && lpBuffers && dwBufferCount > 0) {
        logic::Ipv4Endpoint ep{};
        if (logic::get_ipv4_endpoint(lpTo, iTolen, ep) && ep.portNet != 0 && is_lan_broadcast_or_multicast_ipv4(ep.ipNet)) {
            TlsReentryGuard guard(g_lanTls);
            if (guard.entered) {
                if (dwBufferCount == 1 && lpBuffers[0].buf && lpBuffers[0].len > 0) {
                    mirror_udp_broadcast(s, lpBuffers[0].buf, static_cast<int>(lpBuffers[0].len), 0, ep);
                } else {
                    size_t total = 0;
                    for (DWORD i = 0; i < dwBufferCount; ++i) total += lpBuffers[i].len;
                    if (total > 0 && total <= 65507) {
                        std::vector<char> flat;
                        flat.reserve(total);
                        for (DWORD i = 0; i < dwBufferCount; ++i) {
                            if (lpBuffers[i].buf && lpBuffers[i].len > 0) {
                                flat.insert(flat.end(), lpBuffers[i].buf, lpBuffers[i].buf + lpBuffers[i].len);
                            }
                        }
                        if (!flat.empty()) {
                            mirror_udp_broadcast(s, flat.data(), static_cast<int>(flat.size()), 0, ep);
                        }
                    }
                }
            }
        }
    }
    return rc;
}

int WSAAPI Detour_connect(SOCKET s, const sockaddr* name, int namelen) {
    if (!g_origConnect) return SOCKET_ERROR;
    sockaddr_storage redir{};
    int redirLen = 0;
    if (maybe_rewrite_direct_tcp_target(name, namelen, redir, redirLen)) {
        return g_origConnect(s, reinterpret_cast<const sockaddr*>(&redir), redirLen);
    }
    ensure_virtual_loopback_source_bind(s, name, namelen);
    return g_origConnect(s, name, namelen);
}

int WSAAPI Detour_WSAConnect(SOCKET s, const sockaddr* name, int namelen,
                             LPWSABUF lpCallerData, LPWSABUF lpCalleeData, LPQOS lpSQOS, LPQOS lpGQOS) {
    if (!g_origWsaConnect) return SOCKET_ERROR;
    sockaddr_storage redir{};
    int redirLen = 0;
    if (maybe_rewrite_direct_tcp_target(name, namelen, redir, redirLen)) {
        return g_origWsaConnect(s, reinterpret_cast<const sockaddr*>(&redir), redirLen,
                                lpCallerData, lpCalleeData, lpSQOS, lpGQOS);
    }
    ensure_virtual_loopback_source_bind(s, name, namelen);
    return g_origWsaConnect(s, name, namelen, lpCallerData, lpCalleeData, lpSQOS, lpGQOS);
}

// ConnectEx (mswsock) só é obtido por WSAIoctl(SIO_GET_EXTENSION_FUNCTION_POINTER): é o que o .NET usa no
// Socket.ConnectAsync. O ponteiro devolvido é interceptado na primeira vez que o jogo o pede.
using ConnectExFn = BOOL(PASCAL*)(SOCKET, const sockaddr*, int, PVOID, DWORD, LPDWORD, LPOVERLAPPED);
const GUID kWsaIdConnectEx = {0x25A207B9, 0xDDF3, 0x4660, {0x8E, 0xE9, 0x76, 0xE5, 0x8C, 0x74, 0x06, 0x3E}};

ConnectExFn           g_origConnectEx   = nullptr;
std::atomic<void*>    g_connectExTarget{nullptr};
std::atomic<bool>     g_connectExOtherLogged{false};

BOOL PASCAL Detour_ConnectEx(SOCKET s, const sockaddr* name, int namelen, PVOID lpSendBuffer, DWORD dwSendDataLength,
                             LPDWORD lpdwBytesSent, LPOVERLAPPED lpOverlapped) {
    if (!g_origConnectEx) {
        if (g_fnWsaSetLastErr) g_fnWsaSetLastErr(WSAEINVAL);
        return FALSE;
    }
    sockaddr_storage redir{};
    int redirLen = 0;
    if (maybe_rewrite_direct_tcp_target(name, namelen, redir, redirLen)) {
        return g_origConnectEx(s, reinterpret_cast<const sockaddr*>(&redir), redirLen,
                               lpSendBuffer, dwSendDataLength, lpdwBytesSent, lpOverlapped);
    }
    // O ConnectEx exige socket já com bind (o .NET faz bind em Any:0 antes): aqui só ajuda se ainda não tiver bind
    ensure_virtual_loopback_source_bind(s, name, namelen);
    return g_origConnectEx(s, name, namelen, lpSendBuffer, dwSendDataLength, lpdwBytesSent, lpOverlapped);
}

void maybe_hook_connectex(void* target) {
    if (!target) return;
    void* expected = nullptr;
    if (!g_connectExTarget.compare_exchange_strong(expected, target)) {
        if (expected != target && !g_connectExOtherLogged.exchange(true)) {
            hook_log("ConnectEx from another provider (0x%p) left unhooked; already hooked 0x%p.", target, expected);
        }
        return;
    }
    if (MH_CreateHook(target, reinterpret_cast<void*>(&Detour_ConnectEx), reinterpret_cast<void**>(&g_origConnectEx)) == MH_OK &&
        MH_EnableHook(target) == MH_OK) {
        hook_log("Hooked ConnectEx (0x%p) obtained via WSAIoctl(SIO_GET_EXTENSION_FUNCTION_POINTER).", target);
    } else {
        g_origConnectEx = nullptr;
        g_connectExTarget.store(nullptr);
    }
}

using WsaIoctlFn = int(WSAAPI*)(SOCKET, DWORD, LPVOID, DWORD, LPVOID, DWORD, LPDWORD, LPWSAOVERLAPPED,
                                LPWSAOVERLAPPED_COMPLETION_ROUTINE);
WsaIoctlFn g_origWsaIoctl = nullptr;

int WSAAPI Detour_WSAIoctl(SOCKET s, DWORD dwIoControlCode, LPVOID lpvInBuffer, DWORD cbInBuffer, LPVOID lpvOutBuffer,
                           DWORD cbOutBuffer, LPDWORD lpcbBytesReturned, LPWSAOVERLAPPED lpOverlapped,
                           LPWSAOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine) {
    if (!g_origWsaIoctl) return SOCKET_ERROR;
    const int rc = g_origWsaIoctl(s, dwIoControlCode, lpvInBuffer, cbInBuffer, lpvOutBuffer, cbOutBuffer,
                                  lpcbBytesReturned, lpOverlapped, lpCompletionRoutine);
    if (rc == 0 && dwIoControlCode == SIO_GET_EXTENSION_FUNCTION_POINTER && is_active() &&
        (has_flag(sf::HookFlag_LanSocketBridge) || has_flag(sf::HookFlag_VirtualLoopbackIp)) &&
        lpvInBuffer && cbInBuffer >= sizeof(GUID) && lpvOutBuffer && cbOutBuffer >= sizeof(void*) &&
        IsEqualGUID(*reinterpret_cast<const GUID*>(lpvInBuffer), kWsaIdConnectEx)) {
        TlsReentryGuard guard(g_lanTls);
        if (guard.entered) {
            const int savedErr = g_fnWsaGetLastErr ? g_fnWsaGetLastErr() : 0;
            maybe_hook_connectex(*reinterpret_cast<void**>(lpvOutBuffer));
            if (g_fnWsaSetLastErr) g_fnWsaSetLastErr(savedErr);
        }
    }
    return rc;
}

CloseSocketFn g_origCloseSocket = nullptr;

int WSAAPI Detour_closesocket(SOCKET s) {
    forget_socket(s);
    return g_origCloseSocket ? g_origCloseSocket(s) : SOCKET_ERROR;
}

int WSAAPI Detour_gethostname(char* name, int namelen) {
    if (is_active() && (has_flag(sf::HookFlag_IdentityIsolate) || has_flag(sf::HookFlag_VirtualLoopbackIp)) &&
        !is_caller_os_or_driver_module()) {
        if (!name || namelen <= 0) {
            if (g_fnWsaSetLastErr) g_fnWsaSetLastErr(WSAEFAULT);
            return SOCKET_ERROR;
        }
        char buf[32]{};
        const int n = std::snprintf(buf, sizeof(buf), "SplitForge-P%u", static_cast<unsigned>(state().cfg.playerIndex + 1));
        if (n < 0 || n + 1 > namelen) {
            if (g_fnWsaSetLastErr) g_fnWsaSetLastErr(WSAEFAULT);
            return SOCKET_ERROR;
        }
        std::memcpy(name, buf, static_cast<size_t>(n + 1));
        if (state().sharedCfg) InterlockedIncrement(&state().sharedCfg->identitySpoofs);
        return 0;
    }
    return g_origGetHostName ? g_origGetHostName(name, namelen) : SOCKET_ERROR;
}

}  // namespace

bool install_lan_socket_hooks() {
    g_lanTls.init();
    HMODULE ws2 = GetModuleHandleW(L"ws2_32.dll");
    if (!ws2) ws2 = LoadLibraryW(L"ws2_32.dll");
    if (!ws2) return false;

    g_fnRecvFrom      = reinterpret_cast<RecvFromFn>(reinterpret_cast<void*>(GetProcAddress(ws2, "recvfrom")));
    g_fnSocket        = reinterpret_cast<SocketFn>(reinterpret_cast<void*>(GetProcAddress(ws2, "socket")));
    g_fnCloseSocket   = reinterpret_cast<CloseSocketFn>(reinterpret_cast<void*>(GetProcAddress(ws2, "closesocket")));
    g_fnGetSockOpt    = reinterpret_cast<GetSockOptFn>(reinterpret_cast<void*>(GetProcAddress(ws2, "getsockopt")));
    g_fnSetSockOpt    = reinterpret_cast<SetSockOptFn>(reinterpret_cast<void*>(GetProcAddress(ws2, "setsockopt")));
    g_fnGetSockName   = reinterpret_cast<GetSockNameFn>(reinterpret_cast<void*>(GetProcAddress(ws2, "getsockname")));
    g_fnWsaGetLastErr = reinterpret_cast<WsaGetLastErrFn>(reinterpret_cast<void*>(GetProcAddress(ws2, "WSAGetLastError")));
    g_fnWsaSetLastErr = reinterpret_cast<WsaSetLastErrFn>(reinterpret_cast<void*>(GetProcAddress(ws2, "WSASetLastError")));

    bool any = false;
    auto try_hook = [&](const char* name, void* detour, void** orig) -> bool {
        if (void* addr = reinterpret_cast<void*>(GetProcAddress(ws2, name))) {
            if (MH_CreateHook(addr, detour, orig) == MH_OK) {
                any = true;
                return true;
            }
        }
        return false;
    };

    try_hook("bind",        reinterpret_cast<void*>(&Detour_bind),        reinterpret_cast<void**>(&g_origBind));
    try_hook("connect",     reinterpret_cast<void*>(&Detour_connect),     reinterpret_cast<void**>(&g_origConnect));
    try_hook("WSAConnect",  reinterpret_cast<void*>(&Detour_WSAConnect),  reinterpret_cast<void**>(&g_origWsaConnect));
    try_hook("sendto",      reinterpret_cast<void*>(&Detour_sendto),      reinterpret_cast<void**>(&g_origSendTo));
    try_hook("WSASendTo",   reinterpret_cast<void*>(&Detour_WSASendTo),   reinterpret_cast<void**>(&g_origWsaSendTo));
    try_hook("gethostname", reinterpret_cast<void*>(&Detour_gethostname), reinterpret_cast<void**>(&g_origGetHostName));
    try_hook("WSAIoctl",    reinterpret_cast<void*>(&Detour_WSAIoctl),    reinterpret_cast<void**>(&g_origWsaIoctl));
    if (try_hook("closesocket", reinterpret_cast<void*>(&Detour_closesocket), reinterpret_cast<void**>(&g_origCloseSocket))) {
        // As chamadas internas (RPC do DirectNet) usam o trampolim para não passar pelo próprio hook
        g_fnCloseSocket = g_origCloseSocket;
    }

    if (any) {
        if (has_flag(sf::HookFlag_LanSocketBridge))   record_active_hook_flag(sf::HookFlag_LanSocketBridge);
        if (has_flag(sf::HookFlag_VirtualLoopbackIp)) record_active_hook_flag(sf::HookFlag_VirtualLoopbackIp);
        hook_log("Installed native LAN Socket Virtualizer & ForceBindIP (ctrlPort=%u, peers=%u, virtualIP=127.0.0.%u).",
                 static_cast<unsigned>(state().cfg.directTunnelCtrlPort),
                 state().cfg.lanRelayPeerCount,
                 static_cast<unsigned>((state().cfg.virtualLoopbackIpNet >> 24) & 0xFFu));
        return true;
    }
    return false;
}

}  // namespace sf::hook
