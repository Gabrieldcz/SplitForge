// O fd_set padrão do MinGW só cabe 64 sockets; cada amigo usa vários (entrada UDP, respostas, streams TCP).
#ifndef FD_SETSIZE
#define FD_SETSIZE 512
#endif

#include "core/network/direct_tunnel.hpp"

#include "core/diagnostics/logger.hpp"
#include "shared/utf8_util.hpp"

#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <unordered_map>
#include <vector>

namespace sf {

namespace {

constexpr uint8_t kProtoVer       = 2;
constexpr uint8_t kMsgPunchHello  = 0x01;
constexpr uint8_t kMsgPunchAck    = 0x02;
constexpr uint8_t kMsgPing        = 0x03;
constexpr uint8_t kMsgPong        = 0x04;
constexpr uint8_t kMsgUdpPacket   = 0x10;
constexpr uint8_t kMsgTcpOpen     = 0x20;
constexpr uint8_t kMsgTcpOpenAck  = 0x21;
constexpr uint8_t kMsgTcpData     = 0x22;
constexpr uint8_t kMsgTcpAck      = 0x23;
constexpr uint8_t kMsgTcpClose    = 0x24;

constexpr uint32_t kHelloMagic    = 0x5346444Eu;  // "SFDN"
constexpr uint32_t kRpcReqMagic   = 0x53464350u;  // "SFCP"
constexpr uint32_t kRpcRespMagic  = 0x53464352u;  // "SFCR"

constexpr size_t   kTcpChunkSize  = 1024;
constexpr uint32_t kTcpMaxWindow  = 32;
constexpr size_t   kMaxStreamsPerPeer = 64;
constexpr uint16_t kSteamPortSpan     = 31;  // gbe/Goldberg move cada instância para a próxima porta (47584, 47585, ...)

void wr16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[1] = static_cast<uint8_t>(v & 0xFFu);
}

void wr32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<uint8_t>(v & 0xFFu);
}

void wr64(uint8_t* p, uint64_t v) {
    wr32(p, static_cast<uint32_t>(v >> 32));
    wr32(p + 4, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}

uint16_t rd16(const uint8_t* p) {
    return static_cast<uint16_t>((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}

uint32_t rd32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

uint64_t rd64(const uint8_t* p) {
    return (uint64_t(rd32(p)) << 32) | uint64_t(rd32(p + 4));
}

bool sha256_raw(const uint8_t* data, size_t len, std::array<uint8_t, 32>& out) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return false;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    bool ok = false;
    if (BCryptCreateHash(hAlg, &hHash, nullptr, 0, nullptr, 0, 0) == 0) {
        if (BCryptHashData(hHash, const_cast<PUCHAR>(data), static_cast<ULONG>(len), 0) == 0 &&
            BCryptFinishHash(hHash, out.data(), 32, 0) == 0) {
            ok = true;
        }
        BCryptDestroyHash(hHash);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

bool hmac_sha256(const std::array<uint8_t, 32>& key, const uint8_t* data, size_t len, std::array<uint8_t, 32>& out) {
    std::array<uint8_t, 64> kPad{};
    std::memcpy(kPad.data(), key.data(), 32);

    std::vector<uint8_t> inner(64 + len);
    for (size_t i = 0; i < 64; ++i) inner[i] = kPad[i] ^ 0x36u;
    if (len > 0) std::memcpy(inner.data() + 64, data, len);

    std::array<uint8_t, 32> innerHash{};
    if (!sha256_raw(inner.data(), inner.size(), innerHash)) return false;

    uint8_t outer[64 + 32]{};
    for (size_t i = 0; i < 64; ++i) outer[i] = kPad[i] ^ 0x5Cu;
    std::memcpy(outer + 64, innerHash.data(), 32);
    return sha256_raw(outer, sizeof(outer), out);
}

bool hex_to_bytes16(const std::string& hex, std::array<uint8_t, 16>& out) {
    if (hex.size() != 32) return false;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    for (size_t i = 0; i < 16; ++i) {
        const int hi = nib(hex[i * 2]);
        const int lo = nib(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

void set_nonblocking(SOCKET s) {
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
}

void disable_udp_connreset(SOCKET s) {
    // Evita que erros ICMP de porta inalcançável do Windows (WSAECONNRESET 10054) derrubem os sockets UDP compartilhados
    BOOL newBehavior = FALSE;
    DWORD bytesRet = 0;
    constexpr DWORD kSioUdpConnreset = 0x9800000Cu;
    WSAIoctl(s, kSioUdpConnreset, &newBehavior, sizeof(newBehavior), nullptr, 0, &bytesRet, nullptr, nullptr);
}

struct EndpointAddr {
    bool        isIpv6 = false;
    sockaddr_in  v4{};
    sockaddr_in6 v6{};

    std::string to_string() const {
        if (isIpv6) {
            char buf[INET6_ADDRSTRLEN]{};
            inet_ntop(AF_INET6, const_cast<in6_addr*>(&v6.sin6_addr), buf, sizeof(buf));
            return "[" + std::string(buf) + "]:" + std::to_string(ntohs(v6.sin6_port));
        }
        char buf[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, const_cast<in_addr*>(&v4.sin_addr), buf, sizeof(buf));
        return std::string(buf) + ":" + std::to_string(ntohs(v4.sin_port));
    }

    static bool make_v4(const std::string& ip, uint16_t port, EndpointAddr& out) {
        if (ip.empty() || port == 0) return false;
        out = EndpointAddr{};
        out.isIpv6        = false;
        out.v4.sin_family = AF_INET;
        out.v4.sin_port   = htons(port);
        return inet_pton(AF_INET, ip.c_str(), &out.v4.sin_addr) == 1;
    }

    static bool make_v6(const std::string& ip, uint16_t port, EndpointAddr& out) {
        if (ip.empty() || port == 0) return false;
        out = EndpointAddr{};
        out.isIpv6         = true;
        out.v6.sin6_family = AF_INET6;
        out.v6.sin6_port   = htons(port);
        return inet_pton(AF_INET6, ip.c_str(), &out.v6.sin6_addr) == 1;
    }
};

SOCKET bind_loopback_udp(const std::string& bindIp, uint16_t port, bool allowReuse, uint16_t* outPort = nullptr) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    if (allowReuse) {
        BOOL reuse = TRUE;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    }
    BOOL bcast = TRUE;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
    disable_udp_connreset(s);
    set_nonblocking(s);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(port);
    if (inet_pton(AF_INET, bindIp.c_str(), &addr.sin_addr) != 1) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    if (bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    if (outPort) {
        sockaddr_in actual{};
        int len = sizeof(actual);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&actual), &len) == 0) {
            *outPort = ntohs(actual.sin_port);
        }
    }
    return s;
}

SOCKET bind_loopback_tcp_listener(const std::string& bindIp, uint16_t port, uint16_t* outPort = nullptr) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    BOOL reuse = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    set_nonblocking(s);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(port);
    if (inet_pton(AF_INET, bindIp.c_str(), &addr.sin_addr) != 1) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    if (bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 || listen(s, 16) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    if (outPort) {
        sockaddr_in actual{};
        int len = sizeof(actual);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&actual), &len) == 0) {
            *outPort = ntohs(actual.sin_port);
        }
    }
    return s;
}

uint64_t stream_key(uint8_t slot, uint32_t sid) {
    return (uint64_t(slot) << 32) | uint64_t(sid);
}

}  // namespace

bool direct_crypto_derive_keys(const std::string& hexKey32,
                               std::array<uint8_t, 32>& outEncKey,
                               std::array<uint8_t, 32>& outMacKey) {
    std::array<uint8_t, 16> raw{};
    if (!hex_to_bytes16(hexKey32, raw)) return false;

    std::vector<uint8_t> encIn(16 + 16);
    std::memcpy(encIn.data(), "SF_DIRECT_ENC_V2", 16);
    std::memcpy(encIn.data() + 16, raw.data(), 16);

    std::vector<uint8_t> macIn(16 + 16);
    std::memcpy(macIn.data(), "SF_DIRECT_MAC_V2", 16);
    std::memcpy(macIn.data() + 16, raw.data(), 16);

    return sha256_raw(encIn.data(), encIn.size(), outEncKey) &&
           sha256_raw(macIn.data(), macIn.size(), outMacKey);
}

bool direct_crypto_seal(const std::array<uint8_t, 32>& encKey,
                        const std::array<uint8_t, 32>& macKey,
                        uint8_t msgType,
                        const uint8_t* plain,
                        size_t plainLen,
                        std::vector<uint8_t>& outPacket) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) return false;
    if (BCryptSetProperty(hAlg, BCRYPT_CHAINING_MODE,
                          reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_CBC)),
                          static_cast<ULONG>(sizeof(BCRYPT_CHAIN_MODE_CBC)), 0) != 0) {
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return false;
    }

    BCRYPT_KEY_HANDLE hKey = nullptr;
    bool ok = false;
    if (BCryptGenerateSymmetricKey(hAlg, &hKey, nullptr, 0,
                                   const_cast<PUCHAR>(encKey.data()), 32, 0) == 0) {
        uint8_t ivOrig[16]{};
        BCryptGenRandom(nullptr, ivOrig, 16, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        uint8_t ivWork[16]{};
        std::memcpy(ivWork, ivOrig, 16);

        uint8_t dummy = 0;
        PUCHAR inPtr = (plain && plainLen > 0) ? const_cast<PUCHAR>(plain) : &dummy;
        ULONG cbCipher = 0;
        if (BCryptEncrypt(hKey, inPtr, static_cast<ULONG>(plainLen), nullptr, ivWork, 16,
                          nullptr, 0, &cbCipher, BCRYPT_BLOCK_PADDING) == 0) {
            outPacket.resize(4 + 16 + cbCipher + 16);
            outPacket[0] = 'S';
            outPacket[1] = 'F';
            outPacket[2] = kProtoVer;
            outPacket[3] = msgType;
            std::memcpy(outPacket.data() + 4, ivOrig, 16);
            std::memcpy(ivWork, ivOrig, 16);

            ULONG cbOut = 0;
            if (BCryptEncrypt(hKey, inPtr, static_cast<ULONG>(plainLen), nullptr, ivWork, 16,
                              outPacket.data() + 20, cbCipher, &cbOut, BCRYPT_BLOCK_PADDING) == 0) {
                outPacket.resize(20 + cbOut + 16);
                std::array<uint8_t, 32> tag{};
                if (hmac_sha256(macKey, outPacket.data(), 20 + cbOut, tag)) {
                    std::memcpy(outPacket.data() + 20 + cbOut, tag.data(), 16);
                    ok = true;
                }
            }
        }
        BCryptDestroyKey(hKey);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

bool direct_crypto_open(const std::array<uint8_t, 32>& encKey,
                        const std::array<uint8_t, 32>& macKey,
                        const uint8_t* packet,
                        size_t packetLen,
                        uint8_t& outMsgType,
                        std::vector<uint8_t>& outPlain) {
    if (!packet || packetLen < 4 + 16 + 16 + 16) return false;
    if (packet[0] != 'S' || packet[1] != 'F' || packet[2] != kProtoVer) return false;

    const size_t macOffset = packetLen - 16;
    std::array<uint8_t, 32> expectTag{};
    if (!hmac_sha256(macKey, packet, macOffset, expectTag)) return false;

    uint8_t diff = 0;
    for (int i = 0; i < 16; ++i) {
        diff |= static_cast<uint8_t>(expectTag[i] ^ packet[macOffset + i]);
    }
    if (diff != 0) return false;

    const size_t cipherLen = macOffset - 20;
    if (cipherLen == 0 || (cipherLen % 16) != 0) return false;

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) return false;
    if (BCryptSetProperty(hAlg, BCRYPT_CHAINING_MODE,
                          reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_CBC)),
                          static_cast<ULONG>(sizeof(BCRYPT_CHAIN_MODE_CBC)), 0) != 0) {
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return false;
    }

    BCRYPT_KEY_HANDLE hKey = nullptr;
    bool ok = false;
    if (BCryptGenerateSymmetricKey(hAlg, &hKey, nullptr, 0,
                                   const_cast<PUCHAR>(encKey.data()), 32, 0) == 0) {
        uint8_t ivWork[16]{};
        std::memcpy(ivWork, packet + 4, 16);
        outPlain.resize(cipherLen);
        ULONG cbPlain = 0;
        if (BCryptDecrypt(hKey, const_cast<PUCHAR>(packet + 20), static_cast<ULONG>(cipherLen),
                          nullptr, ivWork, 16, outPlain.data(), static_cast<ULONG>(outPlain.size()),
                          &cbPlain, BCRYPT_BLOCK_PADDING) == 0) {
            outPlain.resize(cbPlain);
            outMsgType = packet[3];
            ok = true;
        }
        BCryptDestroyKey(hKey);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

struct DirectTunnel::Impl {
    struct Peer {
        uint8_t      slot          = 0;
        uint32_t     clientNonce   = 0;
        EndpointAddr ep{};
        bool         connected     = false;
        int          rttMs         = -1;
        uint64_t     lastRxMs      = 0;
        uint64_t     lastPingMs    = 0;
        uint64_t     rxPkts        = 0;
        uint64_t     txPkts        = 0;
        // Sockets UDP locais de entrada no Host, um por convidado (ex.: 127.10.0.<slot>:steamPort)
        std::vector<std::pair<SOCKET, uint16_t>> hostIngressUdp;
    };

    struct UdpProxy {
        SOCKET      sock            = INVALID_SOCKET;
        uint16_t    localPort       = 0;
        uint16_t    remoteDstPort   = 0;
        uint8_t     flags           = 0;  // bit0=broadcast, bit1=steamPort
        std::string bindIp;
    };

    struct HostUdpReplySock {
        SOCKET      sock         = INVALID_SOCKET;
        uint8_t     peerSlot     = 0;
        uint16_t    guestSrcPort = 0;
        uint64_t    lastUsedMs   = 0;
    };

    struct TcpForwarder {
        SOCKET      listenSock = INVALID_SOCKET;
        uint16_t    localPort  = 0;
        uint8_t     targetSlot = 0;
        uint16_t    remotePort = 0;
        std::string bindIp;
    };

    struct PendingChunk {
        std::vector<uint8_t> data;
        uint64_t             lastSentMs = 0;
        int                  retries    = 0;
    };

    struct TcpStream {
        uint32_t                             streamId        = 0;
        uint8_t                              peerSlot        = 0;
        SOCKET                               sock            = INVALID_SOCKET;
        bool                                 localConnecting = false;
        bool                                 remoteReady     = false;
        bool                                 localReadEof    = false;
        bool                                 remoteClosed    = false;
        bool                                 closeSent       = false;
        uint32_t                             remoteFinalSeq  = 0;
        uint32_t                             nextSendSeq     = 0;
        uint32_t                             ackedSeq        = 0;
        uint32_t                             nextRecvSeq     = 0;
        std::map<uint32_t, PendingChunk>     inFlight;
        std::map<uint32_t, std::vector<uint8_t>> reorderBuf;
        std::vector<uint8_t>                 localTxBuf;
        uint64_t                             lastActivityMs  = 0;
    };

    DirectTunnelMode   mode = DirectTunnelMode::Stopped;
    DirectTunnelConfig cfg{};
    DirectInvite       guestInvite{};
    uint32_t           myClientNonce = 0;

    std::array<uint8_t, 32> encKey{};
    std::array<uint8_t, 32> macKey{};

    SOCKET   udp6          = INVALID_SOCKET;
    SOCKET   udp4          = INVALID_SOCKET;
    SOCKET   ctrlSock      = INVALID_SOCKET;
    SOCKET   guestSteamTx  = INVALID_SOCKET;  // Vinculado a 127.10.0.1:0 para o Convidado ver o IP do Host como 127.10.0.1!
    uint16_t boundV6Port   = 0;
    uint16_t boundV4Port   = 0;
    uint16_t ctrlPort      = 0;

    // Candidatos do Convidado e alvos de hole-punch de saída do Host
    std::vector<EndpointAddr> punchTargets;
    uint64_t                  punchUntilMs = 0;
    uint64_t                  lastPunchMs  = 0;

    std::map<uint8_t, Peer>                       peers;       // Host: slot 2..9; Convidado: slot 1
    std::vector<UdpProxy>                         guestUdpProxies;
    std::unordered_map<uint16_t, sockaddr_in>     guestClientAddrBySrcPort;
    std::unordered_map<uint16_t, size_t>          guestProxyIdxBySrcPort;
    std::map<uint32_t, HostUdpReplySock>          hostUdpReplies;  // key = (slot << 16) | guestSrcPort

    std::vector<TcpForwarder>                     tcpForwarders;
    std::map<uint64_t, TcpStream>                 tcpStreams;      // chave = (slot << 32) | sid
    uint32_t                                      nextStreamSeq = 1;

    mutable std::mutex statusMu;
    DirectTunnelStatus status;
    std::mutex         cmdMu;
    std::vector<EndpointAddr> pendingPunchAdds;
    std::vector<uint16_t>     pendingGamePorts;
    std::set<uint16_t>        dynamicPorts;  // Protegido por cmdMu: vale na hora, mesmo antes da thread aplicar os sockets

    // Só estas portas locais podem ser alvo de TcpOpen/UDP vindos do outro PC. Sem isso, quem tem o convite
    // alcançaria qualquer serviço que escuta em 127.0.0.1 neste PC.
    bool is_local_port_allowed(uint16_t p) {
        if (p == 0) return false;
        if (cfg.steamPort != 0 && p >= cfg.steamPort &&
            uint32_t(p) <= uint32_t(cfg.steamPort) + kSteamPortSpan) {
            return true;
        }
        if (p == cfg.photonNamePort || p == cfg.photonMasterPort || p == cfg.photonGamePort ||
            p == cfg.photonTcpNamePort || p == cfg.photonTcpMasterPort || p == cfg.photonTcpGamePort) {
            return true;
        }
        if (cfg.photonNamePort == 5058 && p >= 27000 && p <= 27002) return true;  // Portas UDP alternativas do Photon
        if (cfg.gamePort != 0 && p >= cfg.gamePort && uint32_t(p) <= uint32_t(cfg.gamePort) + 2u) return true;
        std::lock_guard<std::mutex> lk(cmdMu);
        return dynamicPorts.count(p) != 0;
    }

    void bump_refused_port() {
        std::lock_guard<std::mutex> lk(statusMu);
        ++status.refusedPortPkts;
    }

    size_t stream_count_for_slot(uint8_t slot) const {
        size_t n = 0;
        for (const auto& [k, st] : tcpStreams) {
            if (st.peerSlot == slot) ++n;
        }
        return n;
    }


    bool send_raw_encrypted(const EndpointAddr& ep, uint8_t msgType, const uint8_t* plain, size_t plainLen) {
        std::vector<uint8_t> pkt;
        if (!direct_crypto_seal(encKey, macKey, msgType, plain, plainLen, pkt)) return false;
        int sent = SOCKET_ERROR;
        if (ep.isIpv6 && udp6 != INVALID_SOCKET) {
            sent = sendto(udp6, reinterpret_cast<const char*>(pkt.data()), static_cast<int>(pkt.size()), 0,
                          reinterpret_cast<const sockaddr*>(&ep.v6), sizeof(ep.v6));
        } else if (!ep.isIpv6 && udp4 != INVALID_SOCKET) {
            sent = sendto(udp4, reinterpret_cast<const char*>(pkt.data()), static_cast<int>(pkt.size()), 0,
                          reinterpret_cast<const sockaddr*>(&ep.v4), sizeof(ep.v4));
        }
        if (sent > 0) {
            std::lock_guard<std::mutex> lk(statusMu);
            ++status.encryptedTxPkts;
            return true;
        }
        return false;
    }

    bool send_to_peer(uint8_t slot, uint8_t msgType, const uint8_t* plain, size_t plainLen) {
        auto it = peers.find(slot);
        if (it == peers.end() || !it->second.connected) return false;
        if (send_raw_encrypted(it->second.ep, msgType, plain, plainLen)) {
            ++it->second.txPkts;
            return true;
        }
        return false;
    }

    void ensure_host_peer_udp_ingress(Peer& peer, uint16_t port) {
        if (port == 0) return;
        for (const auto& kv : peer.hostIngressUdp) {
            if (kv.second == port) return;
        }
        const std::string vip = DirectTunnel::virtual_ip_for_slot(peer.slot);
        SOCKET s = bind_loopback_udp(vip, port, true);
        if (s != INVALID_SOCKET) {
            peer.hostIngressUdp.push_back({s, port});
        }
    }

    void ensure_guest_udp_proxy(const std::string& bindIp, uint16_t localPort, uint16_t remoteDstPort, uint8_t flags) {
        if (localPort == 0 || remoteDstPort == 0) return;
        for (const auto& up : guestUdpProxies) {
            if (up.bindIp == bindIp && up.localPort == localPort) return;
        }
        SOCKET s = bind_loopback_udp(bindIp, localPort, true);
        if (s != INVALID_SOCKET) {
            guestUdpProxies.push_back(UdpProxy{s, localPort, remoteDstPort, flags, bindIp});
        }
    }

    uint16_t ensure_tcp_forwarder(const std::string& bindIp, uint16_t requestedLocalPort,
                                  uint8_t targetSlot, uint16_t remotePort) {
        for (const auto& tf : tcpForwarders) {
            if (tf.bindIp == bindIp && tf.targetSlot == targetSlot && tf.remotePort == remotePort &&
                (requestedLocalPort == 0 || tf.localPort == requestedLocalPort)) {
                return tf.localPort;
            }
        }
        uint16_t actualPort = 0;
        SOCKET ls = bind_loopback_tcp_listener(bindIp, requestedLocalPort, &actualPort);
        if (ls == INVALID_SOCKET || actualPort == 0) return 0;
        tcpForwarders.push_back(TcpForwarder{ls, actualPort, targetSlot, remotePort, bindIp});
        return actualPort;
    }

    void send_tcp_chunk(TcpStream& st, uint32_t seq, const std::vector<uint8_t>& data) {
        std::vector<uint8_t> pkt(8 + data.size());
        wr32(pkt.data(), st.streamId);
        wr32(pkt.data() + 4, seq);
        if (!data.empty()) std::memcpy(pkt.data() + 8, data.data(), data.size());
        send_to_peer(st.peerSlot, kMsgTcpData, pkt.data(), pkt.size());
    }

    void send_tcp_ack(uint8_t peerSlot, uint32_t streamId, uint32_t nextExpectedSeq) {
        uint8_t pkt[8]{};
        wr32(pkt, streamId);
        wr32(pkt + 4, nextExpectedSeq);
        send_to_peer(peerSlot, kMsgTcpAck, pkt, sizeof(pkt));
    }

    void send_tcp_close(uint8_t peerSlot, uint32_t streamId, uint32_t finalSeq) {
        uint8_t pkt[8]{};
        wr32(pkt, streamId);
        wr32(pkt + 4, finalSeq);
        send_to_peer(peerSlot, kMsgTcpClose, pkt, sizeof(pkt));
    }

    void close_stream(TcpStream& st) {
        if (st.sock != INVALID_SOCKET) {
            closesocket(st.sock);
            st.sock = INVALID_SOCKET;
        }
    }

    void handle_outer_packet(const EndpointAddr& from, const uint8_t* raw, int len, uint64_t nowMs) {
        uint8_t msgType = 0;
        std::vector<uint8_t> plain;
        if (!direct_crypto_open(encKey, macKey, raw, static_cast<size_t>(len), msgType, plain)) {
            std::lock_guard<std::mutex> lk(statusMu);
            ++status.droppedAuthPkts;
            return;
        }
        {
            std::lock_guard<std::mutex> lk(statusMu);
            ++status.encryptedRxPkts;
        }

        if (msgType == kMsgPunchHello && plain.size() >= 10 && rd32(plain.data()) == kHelloMagic) {
            const uint32_t cNonce = rd32(plain.data() + 4);
            if (mode == DirectTunnelMode::Host) {
                // Acha o slot existente deste clientNonce ou aloca o próximo slot livre (2..9)
                uint8_t slot = 0;
                for (auto& [k, p] : peers) {
                    if (p.clientNonce == cNonce) {
                        slot = k;
                        break;
                    }
                }
                if (slot == 0) {
                    for (uint8_t s = 2; s <= 9; ++s) {
                        if (peers.find(s) == peers.end()) {
                            slot = s;
                            break;
                        }
                    }
                }
                if (slot == 0) return;

                Peer& peer = peers[slot];
                const bool isNew = !peer.connected;
                peer.slot        = slot;
                peer.clientNonce = cNonce;
                peer.ep          = from;
                peer.connected   = true;
                peer.lastRxMs    = nowMs;
                ++peer.rxPkts;

                ensure_host_peer_udp_ingress(peer, cfg.steamPort);
                if (cfg.gamePort != 0) {
                    ensure_host_peer_udp_ingress(peer, cfg.gamePort);
                    ensure_host_peer_udp_ingress(peer, static_cast<uint16_t>(cfg.gamePort + 1));
                    ensure_host_peer_udp_ingress(peer, static_cast<uint16_t>(cfg.gamePort + 2));
                }

                uint8_t ack[11]{};
                wr32(ack, cNonce);
                ack[4] = slot;
                wr16(ack + 5, cfg.steamPort);
                wr16(ack + 7, cfg.photonNamePort);
                wr16(ack + 9, cfg.gamePort);
                send_to_peer(slot, kMsgPunchAck, ack, sizeof(ack));

                if (isNew) {
                    Logger::instance().info(
                        "DirectNet",
                        "Remote friend connected directly (zero VPN!) as " + DirectTunnel::virtual_ip_for_slot(slot) +
                            " from " + from.to_string());
                }
            } else if (mode == DirectTunnelMode::Guest) {
                // O Host mandou um pacote de Hole-Punch simultâneo -> responde HELLO na hora para furar de volta!
                uint8_t hello[10]{};
                wr32(hello, kHelloMagic);
                wr32(hello + 4, myClientNonce);
                wr16(hello + 8, static_cast<uint16_t>(guestInvite.accountOffset));
                send_raw_encrypted(from, kMsgPunchHello, hello, sizeof(hello));
            }
            return;
        }

        if (msgType == kMsgPunchAck && plain.size() >= 11 && mode == DirectTunnelMode::Guest) {
            const uint32_t echoNonce = rd32(plain.data());
            if (echoNonce != myClientNonce) return;
            const uint8_t assignedSlot = plain[4];

            Peer& hostPeer = peers[1];
            const bool firstConnect = !hostPeer.connected;
            hostPeer.slot      = 1;
            hostPeer.ep        = from;
            hostPeer.connected = true;
            hostPeer.lastRxMs  = nowMs;
            ++hostPeer.rxPkts;

            {
                std::lock_guard<std::mutex> lk(statusMu);
                status.connected       = true;
                status.localSlot       = assignedSlot;
                status.activeTransport = from.isIpv6 ? "IPv6 Direto (Sem VPN)" : "IPv4 Direto (Sem VPN)";
            }

            // Manda um PING imediatamente para a UI mostrar o RTT exato logo de cara
            uint8_t ping[8]{};
            wr64(ping, nowMs);
            send_to_peer(1, kMsgPing, ping, sizeof(ping));

            if (firstConnect) {
                Logger::instance().info(
                    "DirectNet",
                    "Connected directly to Host PC " + from.to_string() +
                        " (assigned virtual slot " + DirectTunnel::virtual_ip_for_slot(assignedSlot) + ", zero VPN!).");
            }
            return;
        }

        // Identifica o slot do par remetente
        uint8_t senderSlot = 0;
        if (mode == DirectTunnelMode::Guest) {
            auto it = peers.find(1);
            if (it == peers.end() || !it->second.connected) return;
            senderSlot = 1;
            it->second.ep       = from;
            it->second.lastRxMs = nowMs;
            ++it->second.rxPkts;
        } else {
            for (auto& [s, p] : peers) {
                if (!p.connected || p.ep.isIpv6 != from.isIpv6) continue;
                bool match = false;
                if (from.isIpv6) {
                    match = (p.ep.v6.sin6_port == from.v6.sin6_port &&
                             std::memcmp(&p.ep.v6.sin6_addr, &from.v6.sin6_addr, 16) == 0);
                } else {
                    match = (p.ep.v4.sin_port == from.v4.sin_port &&
                             p.ep.v4.sin_addr.s_addr == from.v4.sin_addr.s_addr);
                }
                if (match) {
                    senderSlot = s;
                    p.lastRxMs = nowMs;
                    ++p.rxPkts;
                    break;
                }
            }
            if (senderSlot == 0) return;
        }

        if (msgType == kMsgPing && plain.size() >= 8) {
            send_to_peer(senderSlot, kMsgPong, plain.data(), 8);
            return;
        }
        if (msgType == kMsgPong && plain.size() >= 8) {
            const uint64_t sentAt = rd64(plain.data());
            if (nowMs >= sentAt && (nowMs - sentAt) < 10000) {
                const int rtt = static_cast<int>(nowMs - sentAt);
                peers[senderSlot].rttMs = rtt;
                if (mode == DirectTunnelMode::Guest) {
                    std::lock_guard<std::mutex> lk(statusMu);
                    status.rttMs = rtt;
                }
            }
            return;
        }

        if (msgType == kMsgUdpPacket && plain.size() >= 5) {
            const uint16_t origSrcPort = rd16(plain.data());
            const uint16_t dstPort     = rd16(plain.data() + 2);
            const uint8_t  flags       = plain[4];
            const uint8_t* payload     = plain.data() + 5;
            const int      payloadLen  = static_cast<int>(plain.size() - 5);

            if (mode == DirectTunnelMode::Host) {
                const uint16_t targetPort = (flags & 0x02u) ? cfg.steamPort : dstPort;
                if (!is_local_port_allowed(targetPort)) {
                    bump_refused_port();
                    return;
                }
                // Entrega o pacote UDP do Convidado no loopback do Host a partir do IP virtual 127.10.0.<senderSlot>
                const uint32_t key = (uint32_t(senderSlot) << 16) | uint32_t(origSrcPort);
                auto it = hostUdpReplies.find(key);
                if (it == hostUdpReplies.end()) {
                    const std::string vip = DirectTunnel::virtual_ip_for_slot(senderSlot);
                    SOCKET rs = bind_loopback_udp(vip, 0, true);
                    if (rs == INVALID_SOCKET) return;
                    it = hostUdpReplies.emplace(key, HostUdpReplySock{rs, senderSlot, origSrcPort, nowMs}).first;
                }
                it->second.lastUsedMs = nowMs;

                sockaddr_in dst{};
                dst.sin_family = AF_INET;
                dst.sin_port   = htons(targetPort);
                inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
                sendto(it->second.sock, reinterpret_cast<const char*>(payload), payloadLen, 0,
                       reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));

                if ((flags & 0x01u) && cfg.deliverLocalBroadcast) {
                    dst.sin_addr.s_addr = INADDR_BROADCAST;
                    sendto(it->second.sock, reinterpret_cast<const char*>(payload), payloadLen, 0,
                           reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                }
            } else {
                // Convidado recebeu UDP do Host
                if (flags & 0x02u) {
                    // Pacote de descoberta LAN da Steam vindo do Host -> entrega A PARTIR DE 127.10.0.1 para o Convidado aprender o IP virtual do Host!
                    if (guestSteamTx != INVALID_SOCKET) {
                        sockaddr_in dst{};
                        dst.sin_family = AF_INET;
                        dst.sin_port   = htons(cfg.steamPort);
                        inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
                        sendto(guestSteamTx, reinterpret_cast<const char*>(payload), payloadLen, 0,
                               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                        if (cfg.deliverLocalBroadcast) {
                            dst.sin_addr.s_addr = INADDR_BROADCAST;
                            sendto(guestSteamTx, reinterpret_cast<const char*>(payload), payloadLen, 0,
                                   reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                        }
                    }
                } else {
                    // Resposta unicast de volta para a porta local original do cliente do Convidado
                    auto addrIt = guestClientAddrBySrcPort.find(dstPort);
                    auto idxIt  = guestProxyIdxBySrcPort.find(dstPort);
                    if (addrIt != guestClientAddrBySrcPort.end() && idxIt != guestProxyIdxBySrcPort.end() &&
                        idxIt->second < guestUdpProxies.size()) {
                        SOCKET ps = guestUdpProxies[idxIt->second].sock;
                        sendto(ps, reinterpret_cast<const char*>(payload), payloadLen, 0,
                               reinterpret_cast<const sockaddr*>(&addrIt->second), sizeof(addrIt->second));
                    }
                }
            }
            {
                std::lock_guard<std::mutex> lk(statusMu);
                ++status.udpRelayed;
            }
            return;
        }

        if (msgType == kMsgTcpOpen && plain.size() >= 6) {
            const uint32_t sid        = rd32(plain.data());
            const uint16_t targetPort = rd16(plain.data() + 4);
            const uint64_t key        = stream_key(senderSlot, sid);

            uint8_t nack[5]{};
            wr32(nack, sid);
            nack[4] = 0;

            // Quem abre o stream marca o bit 31: Host usa 1, Guest usa 0. Assim os ids dos dois lados nunca colidem.
            const bool sidFromHost   = (sid & 0x80000000u) != 0;
            const bool expectHostSid = (mode == DirectTunnelMode::Guest);
            if (sid == 0 || sidFromHost != expectHostSid || tcpStreams.count(key) != 0) {
                // sid inválido ou já em uso: recusa sem mexer no stream existente (antes sobrescrevia e vazava o socket)
                bump_refused_port();
                return;
            }
            if (!is_local_port_allowed(targetPort)) {
                Logger::instance().warn("DirectNet", "TcpOpen recusado para a porta local não anunciada " +
                                                         std::to_string(targetPort) + " (slot " +
                                                         std::to_string(senderSlot) + ").");
                bump_refused_port();
                send_to_peer(senderSlot, kMsgTcpOpenAck, nack, sizeof(nack));
                return;
            }
            if (stream_count_for_slot(senderSlot) >= kMaxStreamsPerPeer) {
                bump_refused_port();
                send_to_peer(senderSlot, kMsgTcpOpenAck, nack, sizeof(nack));
                return;
            }

            SOCKET cs = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            bool ok = false;
            if (cs != INVALID_SOCKET) {
                set_nonblocking(cs);
                BOOL nodelay = TRUE;
                setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
                sockaddr_in dst{};
                dst.sin_family = AF_INET;
                dst.sin_port   = htons(targetPort);
                inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
                const int rc = connect(cs, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                if (rc == 0 || WSAGetLastError() == WSAEWOULDBLOCK) {
                    TcpStream st{};
                    st.streamId        = sid;
                    st.peerSlot        = senderSlot;
                    st.sock            = cs;
                    st.localConnecting = (rc != 0);
                    st.remoteReady     = true;
                    st.lastActivityMs  = nowMs;
                    tcpStreams[key]    = std::move(st);
                    ok = true;
                    std::lock_guard<std::mutex> lk(statusMu);
                    ++status.tcpStreamsOpened;
                } else {
                    closesocket(cs);
                }
            }
            if (!ok) {
                send_to_peer(senderSlot, kMsgTcpOpenAck, nack, sizeof(nack));
            } else if (!tcpStreams[key].localConnecting) {
                uint8_t ack[5]{};
                wr32(ack, sid);
                ack[4] = 1;
                send_to_peer(senderSlot, kMsgTcpOpenAck, ack, sizeof(ack));
            }
            return;
        }

        if (msgType == kMsgTcpOpenAck && plain.size() >= 5) {
            const uint32_t sid = rd32(plain.data());
            const bool ok = (plain[4] != 0);
            auto it = tcpStreams.find(stream_key(senderSlot, sid));  // Só o dono do stream (slot) o alcança
            if (it == tcpStreams.end()) return;
            if (ok) {
                it->second.remoteReady    = true;
                it->second.lastActivityMs = nowMs;
            } else {
                close_stream(it->second);
                tcpStreams.erase(it);
            }
            return;
        }

        if (msgType == kMsgTcpData && plain.size() >= 8) {
            const uint32_t sid = rd32(plain.data());
            const uint32_t seq = rd32(plain.data() + 4);
            auto it = tcpStreams.find(stream_key(senderSlot, sid));  // Só o dono do stream (slot) o alcança
            if (it == tcpStreams.end()) return;
            TcpStream& st = it->second;
            st.lastActivityMs = nowMs;
            if (seq >= st.nextRecvSeq && (seq - st.nextRecvSeq) < (kTcpMaxWindow * 4u) &&
                st.reorderBuf.size() < 128u && st.reorderBuf.find(seq) == st.reorderBuf.end()) {
                st.reorderBuf[seq].assign(plain.begin() + 8, plain.end());
            }
            while (true) {
                auto rit = st.reorderBuf.find(st.nextRecvSeq);
                if (rit == st.reorderBuf.end()) break;
                st.localTxBuf.insert(st.localTxBuf.end(), rit->second.begin(), rit->second.end());
                {
                    std::lock_guard<std::mutex> lk(statusMu);
                    status.tcpBytesRelayed += rit->second.size();
                }
                st.reorderBuf.erase(rit);
                ++st.nextRecvSeq;
            }
            send_tcp_ack(st.peerSlot, sid, st.nextRecvSeq);
            return;
        }

        if (msgType == kMsgTcpAck && plain.size() >= 8) {
            const uint32_t sid = rd32(plain.data());
            const uint32_t ack = rd32(plain.data() + 4);
            auto it = tcpStreams.find(stream_key(senderSlot, sid));  // Só o dono do stream (slot) o alcança
            if (it == tcpStreams.end()) return;
            TcpStream& st = it->second;
            st.lastActivityMs = nowMs;
            if (ack > st.ackedSeq) {
                st.ackedSeq = ack;
                while (!st.inFlight.empty() && st.inFlight.begin()->first < ack) {
                    st.inFlight.erase(st.inFlight.begin());
                }
            }
            return;
        }

        if (msgType == kMsgTcpClose && plain.size() >= 8) {
            const uint32_t sid      = rd32(plain.data());
            const uint32_t finalSeq = rd32(plain.data() + 4);
            auto it = tcpStreams.find(stream_key(senderSlot, sid));  // Só o dono do stream (slot) o alcança
            if (it == tcpStreams.end()) return;
            it->second.remoteClosed   = true;
            it->second.remoteFinalSeq = finalSeq;
            it->second.lastActivityMs = nowMs;
            return;
        }
    }

    void handle_ctrl_rpc() {
        uint8_t req[64]{};
        sockaddr_in from{};
        int fromLen = sizeof(from);
        const int n = recvfrom(ctrlSock, reinterpret_cast<char*>(req), sizeof(req), 0,
                               reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n < 12 || rd32(req) != kRpcReqMagic) return;
        const uint8_t  op         = req[4];
        const uint8_t  targetSlot = req[5];
        const uint16_t targetPort = rd16(req + 6);
        const uint32_t reqId      = rd32(req + 8);

        uint8_t resp[12]{};
        wr32(resp, kRpcRespMagic);
        resp[4] = 0;
        resp[5] = targetSlot;
        wr16(resp + 6, 0);
        wr32(resp + 8, reqId);

        if (op == 1 && targetPort != 0 && peers.find(targetSlot) != peers.end()) {
            const uint16_t relayPort = ensure_tcp_forwarder("127.0.0.1", 0, targetSlot, targetPort);
            if (relayPort != 0) {
                resp[4] = 1;
                wr16(resp + 6, relayPort);
            }
        }
        sendto(ctrlSock, reinterpret_cast<const char*>(resp), sizeof(resp), 0,
               reinterpret_cast<const sockaddr*>(&from), fromLen);
    }

    void sync_status_snapshot() {
        std::lock_guard<std::mutex> lk(statusMu);
        status.peers.clear();
        bool anyConn = false;
        for (const auto& [slot, p] : peers) {
            if (p.connected) anyConn = true;
            DirectPeerSummary ps;
            ps.slot           = slot;
            ps.virtualIp      = DirectTunnel::virtual_ip_for_slot(slot);
            ps.remoteEndpoint = p.ep.to_string();
            ps.connected      = p.connected;
            ps.isIpv6         = p.ep.isIpv6;
            ps.rttMs          = p.rttMs;
            ps.rxPackets      = p.rxPkts;
            ps.txPackets      = p.txPkts;
            status.peers.push_back(std::move(ps));
        }
        status.connected = anyConn;
    }

    void cleanup_sockets() {
        for (auto& [id, st] : tcpStreams) close_stream(st);
        tcpStreams.clear();
        for (auto& tf : tcpForwarders) {
            if (tf.listenSock != INVALID_SOCKET) closesocket(tf.listenSock);
        }
        tcpForwarders.clear();
        for (auto& [k, rs] : hostUdpReplies) {
            if (rs.sock != INVALID_SOCKET) closesocket(rs.sock);
        }
        hostUdpReplies.clear();
        for (auto& up : guestUdpProxies) {
            if (up.sock != INVALID_SOCKET) closesocket(up.sock);
        }
        guestUdpProxies.clear();
        for (auto& [s, p] : peers) {
            for (auto& kv : p.hostIngressUdp) {
                if (kv.first != INVALID_SOCKET) closesocket(kv.first);
            }
            p.hostIngressUdp.clear();
        }
        peers.clear();
        if (guestSteamTx != INVALID_SOCKET) { closesocket(guestSteamTx); guestSteamTx = INVALID_SOCKET; }
        if (ctrlSock     != INVALID_SOCKET) { closesocket(ctrlSock);     ctrlSock     = INVALID_SOCKET; }
        if (udp6         != INVALID_SOCKET) { closesocket(udp6);         udp6         = INVALID_SOCKET; }
        if (udp4         != INVALID_SOCKET) { closesocket(udp4);         udp4         = INVALID_SOCKET; }
    }
};

DirectTunnel::DirectTunnel() = default;

DirectTunnel::~DirectTunnel() {
    stop();
}

std::string DirectTunnel::virtual_ip_for_slot(uint8_t slot) {
    return "127.10.0." + std::to_string(static_cast<unsigned>(slot));
}

bool DirectTunnel::start_host(const DirectTunnelConfig& cfg, std::string* outErr) {
    stop();
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        if (outErr) *outErr = "WSAStartup failed.";
        return false;
    }

    auto* impl = new Impl();
    impl->mode = DirectTunnelMode::Host;
    impl->cfg  = cfg;
    if (impl->cfg.sessionKeyHex.size() != 32) {
        impl->cfg.sessionKeyHex = DirectNat::generate_random_hex_key_128();
    }
    if (!direct_crypto_derive_keys(impl->cfg.sessionKeyHex, impl->encKey, impl->macKey)) {
        delete impl;
        WSACleanup();
        if (outErr) *outErr = "Failed deriving DirectNet session keys.";
        return false;
    }

    // 1. Vincula o socket externo IPv6 (IPV6_V6ONLY=1 para o IPv4 vincular limpo na mesmíssima porta!)
    impl->udp6 = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (impl->udp6 != INVALID_SOCKET) {
        DWORD v6only = 1;
        setsockopt(impl->udp6, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof(v6only));
        disable_udp_connreset(impl->udp6);
        sockaddr_in6 b6{};
        b6.sin6_family = AF_INET6;
        b6.sin6_port   = htons(cfg.tunnelPort);
        if (bind(impl->udp6, reinterpret_cast<const sockaddr*>(&b6), sizeof(b6)) == 0) {
            sockaddr_in6 actual{};
            int len = sizeof(actual);
            if (getsockname(impl->udp6, reinterpret_cast<sockaddr*>(&actual), &len) == 0) {
                impl->boundV6Port = ntohs(actual.sin6_port);
            }
        } else {
            closesocket(impl->udp6);
            impl->udp6 = INVALID_SOCKET;
        }
    }

    // 2. Vincula o socket externo IPv4
    impl->udp4 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (impl->udp4 != INVALID_SOCKET) {
        disable_udp_connreset(impl->udp4);
        sockaddr_in b4{};
        b4.sin_family      = AF_INET;
        b4.sin_addr.s_addr = htonl(INADDR_ANY);
        b4.sin_port        = htons(cfg.tunnelPort ? cfg.tunnelPort : impl->boundV6Port);
        if (bind(impl->udp4, reinterpret_cast<const sockaddr*>(&b4), sizeof(b4)) == 0) {
            sockaddr_in actual{};
            int len = sizeof(actual);
            if (getsockname(impl->udp4, reinterpret_cast<sockaddr*>(&actual), &len) == 0) {
                impl->boundV4Port = ntohs(actual.sin_port);
            }
        } else {
            closesocket(impl->udp4);
            impl->udp4 = INVALID_SOCKET;
        }
    }

    if (impl->udp6 == INVALID_SOCKET && impl->udp4 == INVALID_SOCKET) {
        delete impl;
        WSACleanup();
        if (outErr) *outErr = "Failed binding DirectNet UDP tunnel port " + std::to_string(cfg.tunnelPort);
        return false;
    }

    // 3. Sonda NAT/STUN/UPnP usando EXATAMENTE os sockets vinculados para os mapeamentos de porta do NAT baterem com o nosso túnel!
    NatProbeResult probe;
    if (cfg.probeExternalNat) {
        probe = DirectNat::probe_network(impl->udp6, impl->boundV6Port, impl->udp4, impl->boundV4Port, cfg.tryUpnpMap);
    } else {
        probe.localLanIpv4   = "127.0.0.1";
        probe.hasPublicIpv6  = (impl->udp6 != INVALID_SOCKET);
        probe.publicIpv6     = "::1";
        probe.publicIpv6Port = impl->boundV6Port;
        probe.hasPublicIpv4  = (impl->udp4 != INVALID_SOCKET);
        probe.publicIpv4     = "127.0.0.1";
        probe.publicIpv4Port = impl->boundV4Port;
        probe.summary        = "Loopback DirectNet test mode";
    }

    // Passa os sockets externos para não bloqueantes DEPOIS que as sondagens STUN terminam
    if (impl->udp6 != INVALID_SOCKET) set_nonblocking(impl->udp6);
    if (impl->udp4 != INVALID_SOCKET) set_nonblocking(impl->udp4);

    // 4. Vincula o socket RPC de Controle em localhost (usado pelo HookFlag_LanSocketBridge para roteamento TCP dinâmico por IP virtual)
    impl->ctrlSock = bind_loopback_udp("127.0.0.1", 0, false, &impl->ctrlPort);

    DirectInvite inv{};
    inv.hostIpv6      = probe.hasPublicIpv6 ? probe.publicIpv6 : "";
    inv.hostIpv4      = probe.hasPublicIpv4 ? probe.publicIpv4 : "";
    inv.v6Port        = probe.hasPublicIpv6 ? probe.publicIpv6Port : impl->boundV6Port;
    inv.v4Port        = probe.hasPublicIpv4 ? probe.publicIpv4Port : impl->boundV4Port;
    inv.hostLanIpv4   = probe.localLanIpv4;
    inv.sessionKeyHex = impl->cfg.sessionKeyHex;
    inv.steamPort     = cfg.steamPort;
    inv.photonPort    = cfg.photonNamePort;
    inv.gamePort      = cfg.gamePort;
    inv.accountOffset = cfg.inviteOffset;

    impl->status.mode        = DirectTunnelMode::Host;
    impl->status.running     = true;
    impl->status.localSlot   = 1;
    impl->status.boundV6Port = impl->boundV6Port;
    impl->status.boundV4Port = impl->boundV4Port;
    impl->status.ctrlRpcPort = impl->ctrlPort;
    impl->status.natProbe    = probe;
    impl->status.inviteCode  = DirectNat::encode_direct_invite(inv);

    impl_ = impl;
    ctrlRpcPort_.store(impl->ctrlPort);
    stopFlag_.store(false);
    running_.store(true);

    Logger::instance().info(
        "DirectNet",
        "Started DirectNet Host PC Server (UDP v6=" + std::to_string(impl->boundV6Port) +
            ", v4=" + std::to_string(impl->boundV4Port) +
            ", ctrlRpc=" + std::to_string(impl->ctrlPort) + ") — " + probe.summary);

    worker_ = std::thread([this]() {
        auto* im = impl_;
        while (!stopFlag_.load()) {
            const uint64_t nowMs = GetTickCount64();

            // Esvazia os comandos da thread da UI
            {
                std::lock_guard<std::mutex> lk(im->cmdMu);
                if (!im->pendingPunchAdds.empty()) {
                    for (const auto& ep : im->pendingPunchAdds) im->punchTargets.push_back(ep);
                    im->pendingPunchAdds.clear();
                    im->punchUntilMs = nowMs + 30000;
                    im->lastPunchMs  = 0;
                }
                for (uint16_t gp : im->pendingGamePorts) {
                    for (auto& [slot, p] : im->peers) {
                        im->ensure_host_peer_udp_ingress(p, gp);
                    }
                }
                im->pendingGamePorts.clear();
            }

            // Envia rajadas de Hole-Punch de saída para os códigos de retorno SFP de Convidados colados
            if (!im->punchTargets.empty() && nowMs < im->punchUntilMs && (nowMs - im->lastPunchMs >= 300)) {
                im->lastPunchMs = nowMs;
                uint8_t hello[10]{};
                wr32(hello, kHelloMagic);
                wr32(hello + 4, 0u);
                wr16(hello + 8, 0u);
                for (const auto& ep : im->punchTargets) {
                    im->send_raw_encrypted(ep, kMsgPunchHello, hello, sizeof(hello));
                }
            }

            // PING periódico de keepalive para os convidados conectados
            for (auto& [slot, p] : im->peers) {
                if (p.connected && nowMs - p.lastPingMs >= 2500) {
                    p.lastPingMs = nowMs;
                    uint8_t ping[8]{};
                    wr64(ping, nowMs);
                    im->send_to_peer(slot, kMsgPing, ping, sizeof(ping));
                }
            }

            fd_set rfds, wfds;
            FD_ZERO(&rfds);
            FD_ZERO(&wfds);
            if (im->udp6     != INVALID_SOCKET) FD_SET(im->udp6,     &rfds);
            if (im->udp4     != INVALID_SOCKET) FD_SET(im->udp4,     &rfds);
            if (im->ctrlSock != INVALID_SOCKET) FD_SET(im->ctrlSock, &rfds);
            for (auto& [slot, p] : im->peers) {
                for (auto& kv : p.hostIngressUdp) FD_SET(kv.first, &rfds);
            }
            for (auto& [k, rs] : im->hostUdpReplies) FD_SET(rs.sock, &rfds);
            for (auto& tf : im->tcpForwarders) FD_SET(tf.listenSock, &rfds);
            for (auto& [sid, st] : im->tcpStreams) {
                if (st.sock == INVALID_SOCKET) continue;
                if (st.localConnecting) {
                    FD_SET(st.sock, &wfds);
                } else {
                    if (!st.localReadEof && st.remoteReady && (st.nextSendSeq - st.ackedSeq) < kTcpMaxWindow) {
                        FD_SET(st.sock, &rfds);
                    }
                    if (!st.localTxBuf.empty()) {
                        FD_SET(st.sock, &wfds);
                    }
                }
            }

            timeval tv{};
            tv.tv_sec  = 0;
            tv.tv_usec = 12000;  // Tick de 12ms para RTT e retransmissão ágeis
            const int ready = select(0, &rfds, &wfds, nullptr, &tv);
            const uint64_t tickMs = GetTickCount64();

            if (ready > 0) {
                // 1. Pacotes criptografados externos IPv6 e IPv4
                uint8_t rxBuf[4096]{};
                if (im->udp6 != INVALID_SOCKET && FD_ISSET(im->udp6, &rfds)) {
                    for (int iter = 0; iter < 32; ++iter) {
                        EndpointAddr from{};
                        from.isIpv6 = true;
                        int flen = sizeof(from.v6);
                        const int n = recvfrom(im->udp6, reinterpret_cast<char*>(rxBuf), sizeof(rxBuf), 0,
                                               reinterpret_cast<sockaddr*>(&from.v6), &flen);
                        if (n <= 0) break;
                        im->handle_outer_packet(from, rxBuf, n, tickMs);
                    }
                }
                if (im->udp4 != INVALID_SOCKET && FD_ISSET(im->udp4, &rfds)) {
                    for (int iter = 0; iter < 32; ++iter) {
                        EndpointAddr from{};
                        from.isIpv6 = false;
                        int flen = sizeof(from.v4);
                        const int n = recvfrom(im->udp4, reinterpret_cast<char*>(rxBuf), sizeof(rxBuf), 0,
                                               reinterpret_cast<sockaddr*>(&from.v4), &flen);
                        if (n <= 0) break;
                        im->handle_outer_packet(from, rxBuf, n, tickMs);
                    }
                }
                if (im->ctrlSock != INVALID_SOCKET && FD_ISSET(im->ctrlSock, &rfds)) {
                    im->handle_ctrl_rpc();
                }

                // 2. Entrada UDP local do Host (jogos do Host -> IP virtual do Convidado 127.10.0.<slot>)
                for (auto& [slot, p] : im->peers) {
                    for (auto& kv : p.hostIngressUdp) {
                        if (!FD_ISSET(kv.first, &rfds)) continue;
                        sockaddr_in from{};
                        int flen = sizeof(from);
                        const int n = recvfrom(kv.first, reinterpret_cast<char*>(rxBuf), sizeof(rxBuf) - 5, 0,
                                               reinterpret_cast<sockaddr*>(&from), &flen);
                        if (n <= 0) continue;
                        std::vector<uint8_t> pkt(5 + static_cast<size_t>(n));
                        wr16(pkt.data(), ntohs(from.sin_port));
                        wr16(pkt.data() + 2, kv.second);
                        pkt[4] = (kv.second == im->cfg.steamPort) ? 0x03u : 0x01u;
                        std::memcpy(pkt.data() + 5, rxBuf, static_cast<size_t>(n));
                        im->send_to_peer(slot, kMsgUdpPacket, pkt.data(), pkt.size());
                    }
                }

                // 3. Respostas UDP locais do Host (jogos do Host respondendo para 127.10.0.<slot>:efêmera -> Guest)
                for (auto& [k, rs] : im->hostUdpReplies) {
                    if (!FD_ISSET(rs.sock, &rfds)) continue;
                    sockaddr_in from{};
                    int flen = sizeof(from);
                    const int n = recvfrom(rs.sock, reinterpret_cast<char*>(rxBuf), sizeof(rxBuf) - 5, 0,
                                           reinterpret_cast<sockaddr*>(&from), &flen);
                    if (n <= 0) continue;
                    rs.lastUsedMs = tickMs;
                    std::vector<uint8_t> pkt(5 + static_cast<size_t>(n));
                    wr16(pkt.data(), ntohs(from.sin_port));
                    wr16(pkt.data() + 2, rs.guestSrcPort);
                    pkt[4] = 0x00u;
                    std::memcpy(pkt.data() + 5, rxBuf, static_cast<size_t>(n));
                    im->send_to_peer(rs.peerSlot, kMsgUdpPacket, pkt.data(), pkt.size());
                }

                // 4. Accepts do forwarder TCP local (streams TCP dinâmicos Host -> Guest!)
                for (auto& tf : im->tcpForwarders) {
                    if (!FD_ISSET(tf.listenSock, &rfds)) continue;
                    SOCKET cli = accept(tf.listenSock, nullptr, nullptr);
                    if (cli == INVALID_SOCKET) continue;
                    set_nonblocking(cli);
                    BOOL nodelay = TRUE;
                    setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

                    const uint32_t sid = 0x80000000u | (im->nextStreamSeq++);
                    Impl::TcpStream st{};
                    st.streamId       = sid;
                    st.peerSlot       = tf.targetSlot;
                    st.sock           = cli;
                    st.remoteReady    = false;
                    st.lastActivityMs = tickMs;
                    im->tcpStreams[stream_key(tf.targetSlot, sid)] = std::move(st);

                    uint8_t openPkt[6]{};
                    wr32(openPkt, sid);
                    wr16(openPkt + 4, tf.remotePort);
                    im->send_to_peer(tf.targetSlot, kMsgTcpOpen, openPkt, sizeof(openPkt));
                    std::lock_guard<std::mutex> lk(im->statusMu);
                    ++im->status.tcpStreamsOpened;
                }

                // 5. I/O dos streams TCP ativos
                for (auto it = im->tcpStreams.begin(); it != im->tcpStreams.end(); ) {
                    auto& st = it->second;
                    bool drop = false;
                    if (st.sock != INVALID_SOCKET && st.localConnecting && FD_ISSET(st.sock, &wfds)) {
                        int err = 0;
                        int errLen = sizeof(err);
                        getsockopt(st.sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &errLen);
                        st.localConnecting = false;
                        uint8_t ack[5]{};
                        wr32(ack, st.streamId);
                        ack[4] = (err == 0) ? 1 : 0;
                        im->send_to_peer(st.peerSlot, kMsgTcpOpenAck, ack, sizeof(ack));
                        if (err != 0) drop = true;
                    }
                    if (!drop && st.sock != INVALID_SOCKET && !st.localConnecting) {
                        if (!st.localTxBuf.empty() && FD_ISSET(st.sock, &wfds)) {
                            const int wn = send(st.sock, reinterpret_cast<const char*>(st.localTxBuf.data()),
                                                static_cast<int>(st.localTxBuf.size()), 0);
                            if (wn > 0) {
                                st.localTxBuf.erase(st.localTxBuf.begin(), st.localTxBuf.begin() + wn);
                                st.lastActivityMs = tickMs;
                            } else if (wn < 0 && WSAGetLastError() != WSAEWOULDBLOCK) {
                                drop = true;
                            }
                        }
                        if (!drop && !st.localReadEof && st.remoteReady &&
                            (st.nextSendSeq - st.ackedSeq) < kTcpMaxWindow && FD_ISSET(st.sock, &rfds)) {
                            uint8_t chunk[kTcpChunkSize]{};
                            const int rn = recv(st.sock, reinterpret_cast<char*>(chunk), sizeof(chunk), 0);
                            if (rn > 0) {
                                const uint32_t seq = st.nextSendSeq++;
                                Impl::PendingChunk pc;
                                pc.data.assign(chunk, chunk + rn);
                                pc.lastSentMs = tickMs;
                                im->send_tcp_chunk(st, seq, pc.data);
                                st.inFlight[seq] = std::move(pc);
                                st.lastActivityMs = tickMs;
                                std::lock_guard<std::mutex> lk(im->statusMu);
                                im->status.tcpBytesRelayed += static_cast<uint64_t>(rn);
                            } else if (rn == 0 || (rn < 0 && WSAGetLastError() != WSAEWOULDBLOCK)) {
                                st.localReadEof = true;
                                if (!st.closeSent) {
                                    st.closeSent = true;
                                    im->send_tcp_close(st.peerSlot, st.streamId, st.nextSendSeq);
                                }
                            }
                        }
                    }
                    if (!drop && st.remoteClosed && st.nextRecvSeq >= st.remoteFinalSeq && st.localTxBuf.empty()) {
                        if (st.sock != INVALID_SOCKET) shutdown(st.sock, SD_SEND);
                        if (st.localReadEof && st.inFlight.empty()) drop = true;
                    }
                    if (drop) {
                        im->close_stream(st);
                        it = im->tcpStreams.erase(it);
                    } else {
                        ++it;
                    }
                }
            }

            // Retransmite blocos TCP sem ACK após 75ms e descarta streams ociosos
            for (auto it = im->tcpStreams.begin(); it != im->tcpStreams.end(); ) {
                auto& st = it->second;
                bool dead = false;
                for (auto& [seq, pc] : st.inFlight) {
                    if (tickMs - pc.lastSentMs >= 75) {
                        pc.lastSentMs = tickMs;
                        ++pc.retries;
                        if (pc.retries > 40) {
                            dead = true;
                            break;
                        }
                        im->send_tcp_chunk(st, seq, pc.data);
                    }
                }
                if (dead || (st.remoteClosed && st.nextRecvSeq >= st.remoteFinalSeq && st.localTxBuf.empty() &&
                             tickMs - st.lastActivityMs > 4000)) {
                    im->close_stream(st);
                    it = im->tcpStreams.erase(it);
                } else {
                    ++it;
                }
            }

            im->sync_status_snapshot();
        }
    });
    return true;
}

bool DirectTunnel::start_guest(const DirectInvite& invite, const DirectTunnelConfig& localCfg, std::string* outErr) {
    stop();
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        if (outErr) *outErr = "WSAStartup failed.";
        return false;
    }

    auto* impl = new Impl();
    impl->mode        = DirectTunnelMode::Guest;
    impl->cfg         = localCfg;
    impl->guestInvite = invite;
    if (impl->cfg.steamPort == 0) impl->cfg.steamPort = invite.steamPort;
    if (impl->cfg.gamePort == 0)  impl->cfg.gamePort  = invite.gamePort;

    if (!direct_crypto_derive_keys(invite.sessionKeyHex, impl->encKey, impl->macKey)) {
        delete impl;
        WSACleanup();
        if (outErr) *outErr = "Invalid DirectNet session key in invite code.";
        return false;
    }
    BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&impl->myClientNonce), sizeof(impl->myClientNonce),
                    BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (impl->myClientNonce == 0) impl->myClientNonce = GetCurrentProcessId() ^ static_cast<uint32_t>(GetTickCount64());

    // Faz bind dos sockets UDP externos dual-stack (portas efêmeras por padrão no Guest!)
    impl->udp6 = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (impl->udp6 != INVALID_SOCKET) {
        DWORD v6only = 1;
        setsockopt(impl->udp6, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof(v6only));
        disable_udp_connreset(impl->udp6);
        sockaddr_in6 b6{};
        b6.sin6_family = AF_INET6;
        b6.sin6_port   = htons(0);
        if (bind(impl->udp6, reinterpret_cast<const sockaddr*>(&b6), sizeof(b6)) == 0) {
            sockaddr_in6 actual{};
            int len = sizeof(actual);
            if (getsockname(impl->udp6, reinterpret_cast<sockaddr*>(&actual), &len) == 0) {
                impl->boundV6Port = ntohs(actual.sin6_port);
            }
        } else {
            closesocket(impl->udp6);
            impl->udp6 = INVALID_SOCKET;
        }
    }

    impl->udp4 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (impl->udp4 != INVALID_SOCKET) {
        disable_udp_connreset(impl->udp4);
        sockaddr_in b4{};
        b4.sin_family      = AF_INET;
        b4.sin_addr.s_addr = htonl(INADDR_ANY);
        b4.sin_port        = htons(0);
        if (bind(impl->udp4, reinterpret_cast<const sockaddr*>(&b4), sizeof(b4)) == 0) {
            sockaddr_in actual{};
            int len = sizeof(actual);
            if (getsockname(impl->udp4, reinterpret_cast<sockaddr*>(&actual), &len) == 0) {
                impl->boundV4Port = ntohs(actual.sin_port);
            }
        } else {
            closesocket(impl->udp4);
            impl->udp4 = INVALID_SOCKET;
        }
    }

    if (impl->udp6 == INVALID_SOCKET && impl->udp4 == INVALID_SOCKET) {
        delete impl;
        WSACleanup();
        if (outErr) *outErr = "Failed opening Guest DirectNet UDP sockets.";
        return false;
    }

    // Sonda os endpoints públicos do próprio Guest para ele já ter um código de retorno de hole punch SFP|... se precisar!
    NatProbeResult probe;
    if (localCfg.probeExternalNat) {
        probe = DirectNat::probe_network(impl->udp6, impl->boundV6Port, impl->udp4, impl->boundV4Port, false);
    } else {
        probe.localLanIpv4   = "127.0.0.1";
        probe.hasPublicIpv6  = (impl->udp6 != INVALID_SOCKET);
        probe.publicIpv6     = "::1";
        probe.publicIpv6Port = impl->boundV6Port;
        probe.hasPublicIpv4  = (impl->udp4 != INVALID_SOCKET);
        probe.publicIpv4     = "127.0.0.1";
        probe.publicIpv4Port = impl->boundV4Port;
    }

    if (impl->udp6 != INVALID_SOCKET) set_nonblocking(impl->udp6);
    if (impl->udp4 != INVALID_SOCKET) set_nonblocking(impl->udp4);

    // Monta a lista de candidatos do Host (disputa IPv6, IPv4 público e IPv4 da LAN ao mesmo tempo!)
    EndpointAddr ep{};
    if (EndpointAddr::make_v6(invite.hostIpv6, invite.v6Port, ep)) impl->punchTargets.push_back(ep);
    if (EndpointAddr::make_v4(invite.hostIpv4, invite.v4Port, ep)) impl->punchTargets.push_back(ep);
    if (invite.v6Port != invite.v4Port && EndpointAddr::make_v4(invite.hostIpv4, invite.v6Port, ep)) {
        impl->punchTargets.push_back(ep);
    }
    if (EndpointAddr::make_v4(invite.hostLanIpv4, invite.v6Port ? invite.v6Port : invite.v4Port, ep)) {
        impl->punchTargets.push_back(ep);
    }
    if (impl->punchTargets.empty()) {
        impl->cleanup_sockets();
        delete impl;
        WSACleanup();
        if (outErr) *outErr = "No reachable Host IP/port found in SF2 invite.";
        return false;
    }

    // Faz bind dos proxies locais do Host virtual do Guest em 127.10.0.1!
    impl->ctrlSock     = bind_loopback_udp("127.0.0.1", 0, false, &impl->ctrlPort);
    impl->guestSteamTx = bind_loopback_udp("127.10.0.1", 0, true);

    impl->ensure_guest_udp_proxy("127.10.0.1", impl->cfg.steamPort, invite.steamPort, 0x03u);
    impl->ensure_guest_udp_proxy("127.10.0.1", impl->cfg.photonNamePort, invite.photonPort, 0x00u);
    impl->ensure_guest_udp_proxy("127.10.0.1", impl->cfg.photonMasterPort, impl->cfg.photonMasterPort, 0x00u);
    impl->ensure_guest_udp_proxy("127.10.0.1", impl->cfg.photonGamePort, impl->cfg.photonGamePort, 0x00u);

    // Pré-registra forwarders TCP do Photon em 127.10.0.1 para os clientes TCP Photon do Guest conectarem sem atrito
    impl->ensure_tcp_forwarder("127.10.0.1", impl->cfg.photonTcpNamePort,   1, impl->cfg.photonTcpNamePort);
    impl->ensure_tcp_forwarder("127.10.0.1", impl->cfg.photonTcpMasterPort, 1, impl->cfg.photonTcpMasterPort);
    impl->ensure_tcp_forwarder("127.10.0.1", impl->cfg.photonTcpGamePort,   1, impl->cfg.photonTcpGamePort);

    if (impl->cfg.gamePort != 0) {
        for (uint16_t off = 0; off < 3; ++off) {
            const uint16_t gp = static_cast<uint16_t>(impl->cfg.gamePort + off);
            impl->ensure_guest_udp_proxy("127.10.0.1", gp, gp, 0x00u);
            if (impl->cfg.bindLocalhostGameProxy) {
                impl->ensure_guest_udp_proxy("127.0.0.1", gp, gp, 0x00u);
            }
        }
        impl->ensure_tcp_forwarder("127.10.0.1", impl->cfg.gamePort, 1, impl->cfg.gamePort);
        if (impl->cfg.bindLocalhostGameProxy) {
            impl->ensure_tcp_forwarder("127.0.0.1", impl->cfg.gamePort, 1, impl->cfg.gamePort);
        }
    }

    PunchReturnCode pr{};
    pr.guestIpv6    = probe.hasPublicIpv6 ? probe.publicIpv6 : "";
    pr.guestIpv4    = probe.hasPublicIpv4 ? probe.publicIpv4 : "";
    pr.v6Port       = probe.hasPublicIpv6 ? probe.publicIpv6Port : impl->boundV6Port;
    pr.v4Port       = probe.hasPublicIpv4 ? probe.publicIpv4Port : impl->boundV4Port;
    pr.guestLanIpv4 = probe.localLanIpv4;

    impl->status.mode            = DirectTunnelMode::Guest;
    impl->status.running         = true;
    impl->status.boundV6Port     = impl->boundV6Port;
    impl->status.boundV4Port     = impl->boundV4Port;
    impl->status.ctrlRpcPort     = impl->ctrlPort;
    impl->status.natProbe        = probe;
    impl->status.punchReturnCode = DirectNat::encode_punch_return(pr);

    impl_ = impl;
    ctrlRpcPort_.store(impl->ctrlPort);
    stopFlag_.store(false);
    running_.store(true);

    worker_ = std::thread([this]() {
        auto* im = impl_;
        while (!stopFlag_.load()) {
            const uint64_t nowMs = GetTickCount64();

            // Aplica as portas de jogo dinâmicas adicionadas durante a execução
            {
                std::lock_guard<std::mutex> lk(im->cmdMu);
                for (uint16_t gp : im->pendingGamePorts) {
                    im->ensure_guest_udp_proxy("127.10.0.1", gp, gp, 0x00u);
                    if (im->cfg.bindLocalhostGameProxy) im->ensure_guest_udp_proxy("127.0.0.1", gp, gp, 0x00u);
                    im->ensure_tcp_forwarder("127.10.0.1", gp, 1, gp);
                }
                im->pendingGamePorts.clear();
            }

            // Dispara PUNCH_HELLO criptografado até conectar ao Host!
            auto hostIt = im->peers.find(1);
            const bool isConnected = (hostIt != im->peers.end() && hostIt->second.connected);
            if (!isConnected && (nowMs - im->lastPunchMs >= 300)) {
                im->lastPunchMs = nowMs;
                uint8_t hello[10]{};
                wr32(hello, kHelloMagic);
                wr32(hello + 4, im->myClientNonce);
                wr16(hello + 8, static_cast<uint16_t>(im->guestInvite.accountOffset));
                for (const auto& ep : im->punchTargets) {
                    im->send_raw_encrypted(ep, kMsgPunchHello, hello, sizeof(hello));
                }
            } else if (isConnected && (nowMs - hostIt->second.lastPingMs >= 2500)) {
                hostIt->second.lastPingMs = nowMs;
                uint8_t ping[8]{};
                wr64(ping, nowMs);
                im->send_to_peer(1, kMsgPing, ping, sizeof(ping));
            }

            fd_set rfds, wfds;
            FD_ZERO(&rfds);
            FD_ZERO(&wfds);
            if (im->udp6     != INVALID_SOCKET) FD_SET(im->udp6,     &rfds);
            if (im->udp4     != INVALID_SOCKET) FD_SET(im->udp4,     &rfds);
            if (im->ctrlSock != INVALID_SOCKET) FD_SET(im->ctrlSock, &rfds);
            for (auto& up : im->guestUdpProxies) FD_SET(up.sock, &rfds);
            for (auto& tf : im->tcpForwarders)   FD_SET(tf.listenSock, &rfds);
            for (auto& [sid, st] : im->tcpStreams) {
                if (st.sock == INVALID_SOCKET) continue;
                if (st.localConnecting) {
                    FD_SET(st.sock, &wfds);
                } else {
                    if (!st.localReadEof && st.remoteReady && (st.nextSendSeq - st.ackedSeq) < kTcpMaxWindow) {
                        FD_SET(st.sock, &rfds);
                    }
                    if (!st.localTxBuf.empty()) {
                        FD_SET(st.sock, &wfds);
                    }
                }
            }

            timeval tv{};
            tv.tv_sec  = 0;
            tv.tv_usec = 12000;
            const int ready = select(0, &rfds, &wfds, nullptr, &tv);
            const uint64_t tickMs = GetTickCount64();

            if (ready > 0) {
                uint8_t rxBuf[4096]{};
                if (im->udp6 != INVALID_SOCKET && FD_ISSET(im->udp6, &rfds)) {
                    for (int iter = 0; iter < 32; ++iter) {
                        EndpointAddr from{};
                        from.isIpv6 = true;
                        int flen = sizeof(from.v6);
                        const int n = recvfrom(im->udp6, reinterpret_cast<char*>(rxBuf), sizeof(rxBuf), 0,
                                               reinterpret_cast<sockaddr*>(&from.v6), &flen);
                        if (n <= 0) break;
                        im->handle_outer_packet(from, rxBuf, n, tickMs);
                    }
                }
                if (im->udp4 != INVALID_SOCKET && FD_ISSET(im->udp4, &rfds)) {
                    for (int iter = 0; iter < 32; ++iter) {
                        EndpointAddr from{};
                        from.isIpv6 = false;
                        int flen = sizeof(from.v4);
                        const int n = recvfrom(im->udp4, reinterpret_cast<char*>(rxBuf), sizeof(rxBuf), 0,
                                               reinterpret_cast<sockaddr*>(&from.v4), &flen);
                        if (n <= 0) break;
                        im->handle_outer_packet(from, rxBuf, n, tickMs);
                    }
                }
                if (im->ctrlSock != INVALID_SOCKET && FD_ISSET(im->ctrlSock, &rfds)) {
                    im->handle_ctrl_rpc();
                }

                // Sockets UDP de proxy local do Guest -> criptografa e encaminha ao Host
                for (size_t idx = 0; idx < im->guestUdpProxies.size(); ++idx) {
                    auto& up = im->guestUdpProxies[idx];
                    if (!FD_ISSET(up.sock, &rfds)) continue;
                    sockaddr_in from{};
                    int flen = sizeof(from);
                    const int n = recvfrom(up.sock, reinterpret_cast<char*>(rxBuf), sizeof(rxBuf) - 5, 0,
                                           reinterpret_cast<sockaddr*>(&from), &flen);
                    if (n <= 0) continue;
                    const uint16_t srcPort = ntohs(from.sin_port);
                    im->guestClientAddrBySrcPort[srcPort] = from;
                    im->guestProxyIdxBySrcPort[srcPort]   = idx;

                    std::vector<uint8_t> pkt(5 + static_cast<size_t>(n));
                    wr16(pkt.data(), srcPort);
                    wr16(pkt.data() + 2, up.remoteDstPort);
                    pkt[4] = up.flags;
                    std::memcpy(pkt.data() + 5, rxBuf, static_cast<size_t>(n));
                    im->send_to_peer(1, kMsgUdpPacket, pkt.data(), pkt.size());
                }

                // Accepts do forwarder TCP local (streams TCP Guest -> Host!)
                for (auto& tf : im->tcpForwarders) {
                    if (!FD_ISSET(tf.listenSock, &rfds)) continue;
                    SOCKET cli = accept(tf.listenSock, nullptr, nullptr);
                    if (cli == INVALID_SOCKET) continue;
                    set_nonblocking(cli);
                    BOOL nodelay = TRUE;
                    setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

                    const uint32_t sid = (im->nextStreamSeq++) & 0x7FFFFFFFu;
                    Impl::TcpStream st{};
                    st.streamId       = sid;
                    st.peerSlot       = 1;
                    st.sock           = cli;
                    st.remoteReady    = false;
                    st.lastActivityMs = tickMs;
                    im->tcpStreams[stream_key(tf.targetSlot, sid)] = std::move(st);

                    uint8_t openPkt[6]{};
                    wr32(openPkt, sid);
                    wr16(openPkt + 4, tf.remotePort);
                    im->send_to_peer(1, kMsgTcpOpen, openPkt, sizeof(openPkt));
                    std::lock_guard<std::mutex> lk(im->statusMu);
                    ++im->status.tcpStreamsOpened;
                }

                // I/O dos streams TCP ativos
                for (auto it = im->tcpStreams.begin(); it != im->tcpStreams.end(); ) {
                    auto& st = it->second;
                    bool drop = false;
                    if (st.sock != INVALID_SOCKET && st.localConnecting && FD_ISSET(st.sock, &wfds)) {
                        int err = 0;
                        int errLen = sizeof(err);
                        getsockopt(st.sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &errLen);
                        st.localConnecting = false;
                        uint8_t ack[5]{};
                        wr32(ack, st.streamId);
                        ack[4] = (err == 0) ? 1 : 0;
                        im->send_to_peer(st.peerSlot, kMsgTcpOpenAck, ack, sizeof(ack));
                        if (err != 0) drop = true;
                    }
                    if (!drop && st.sock != INVALID_SOCKET && !st.localConnecting) {
                        if (!st.localTxBuf.empty() && FD_ISSET(st.sock, &wfds)) {
                            const int wn = send(st.sock, reinterpret_cast<const char*>(st.localTxBuf.data()),
                                                static_cast<int>(st.localTxBuf.size()), 0);
                            if (wn > 0) {
                                st.localTxBuf.erase(st.localTxBuf.begin(), st.localTxBuf.begin() + wn);
                                st.lastActivityMs = tickMs;
                            } else if (wn < 0 && WSAGetLastError() != WSAEWOULDBLOCK) {
                                drop = true;
                            }
                        }
                        if (!drop && !st.localReadEof && st.remoteReady &&
                            (st.nextSendSeq - st.ackedSeq) < kTcpMaxWindow && FD_ISSET(st.sock, &rfds)) {
                            uint8_t chunk[kTcpChunkSize]{};
                            const int rn = recv(st.sock, reinterpret_cast<char*>(chunk), sizeof(chunk), 0);
                            if (rn > 0) {
                                const uint32_t seq = st.nextSendSeq++;
                                Impl::PendingChunk pc;
                                pc.data.assign(chunk, chunk + rn);
                                pc.lastSentMs = tickMs;
                                im->send_tcp_chunk(st, seq, pc.data);
                                st.inFlight[seq] = std::move(pc);
                                st.lastActivityMs = tickMs;
                                std::lock_guard<std::mutex> lk(im->statusMu);
                                im->status.tcpBytesRelayed += static_cast<uint64_t>(rn);
                            } else if (rn == 0 || (rn < 0 && WSAGetLastError() != WSAEWOULDBLOCK)) {
                                st.localReadEof = true;
                                if (!st.closeSent) {
                                    st.closeSent = true;
                                    im->send_tcp_close(st.peerSlot, st.streamId, st.nextSendSeq);
                                }
                            }
                        }
                    }
                    if (!drop && st.remoteClosed && st.nextRecvSeq >= st.remoteFinalSeq && st.localTxBuf.empty()) {
                        if (st.sock != INVALID_SOCKET) shutdown(st.sock, SD_SEND);
                        if (st.localReadEof && st.inFlight.empty()) drop = true;
                    }
                    if (drop) {
                        im->close_stream(st);
                        it = im->tcpStreams.erase(it);
                    } else {
                        ++it;
                    }
                }
            }

            // Retransmite blocos TCP sem ACK após 75ms
            for (auto it = im->tcpStreams.begin(); it != im->tcpStreams.end(); ) {
                auto& st = it->second;
                bool dead = false;
                for (auto& [seq, pc] : st.inFlight) {
                    if (tickMs - pc.lastSentMs >= 75) {
                        pc.lastSentMs = tickMs;
                        ++pc.retries;
                        if (pc.retries > 40) {
                            dead = true;
                            break;
                        }
                        im->send_tcp_chunk(st, seq, pc.data);
                    }
                }
                if (dead || (st.remoteClosed && st.nextRecvSeq >= st.remoteFinalSeq && st.localTxBuf.empty() &&
                             tickMs - st.lastActivityMs > 4000)) {
                    im->close_stream(st);
                    it = im->tcpStreams.erase(it);
                } else {
                    ++it;
                }
            }

            im->sync_status_snapshot();
        }
    });
    return true;
}

bool DirectTunnel::add_guest_punch_return(const PunchReturnCode& pr) {
    if (!running_.load() || !impl_) return false;
    std::vector<EndpointAddr> eps;
    EndpointAddr ep{};
    if (EndpointAddr::make_v6(pr.guestIpv6, pr.v6Port, ep)) eps.push_back(ep);
    if (EndpointAddr::make_v4(pr.guestIpv4, pr.v4Port, ep)) eps.push_back(ep);
    if (EndpointAddr::make_v4(pr.guestLanIpv4, pr.v4Port ? pr.v4Port : pr.v6Port, ep)) eps.push_back(ep);
    if (eps.empty()) return false;

    std::lock_guard<std::mutex> lk(impl_->cmdMu);
    for (const auto& e : eps) impl_->pendingPunchAdds.push_back(e);
    Logger::instance().info("DirectNet", "Added Guest Hole-Punch return target (" + std::to_string(eps.size()) + " endpoint(s)).");
    return true;
}

void DirectTunnel::add_dynamic_game_port(uint16_t port) {
    if (!running_.load() || !impl_ || port == 0) return;
    std::lock_guard<std::mutex> lk(impl_->cmdMu);
    impl_->dynamicPorts.insert(port);
    impl_->pendingGamePorts.push_back(port);
}

void DirectTunnel::stop() {
    if (!running_.exchange(false)) return;
    stopFlag_.store(true);
    if (worker_.joinable()) worker_.join();
    ctrlRpcPort_.store(0);
    if (impl_) {
        if (impl_->mode == DirectTunnelMode::Host && impl_->status.natProbe.upnp.mapped) {
            DirectNat::upnp_delete_mapping(impl_->status.natProbe.upnp, impl_->status.natProbe.upnp.mappedPort);
        }
        impl_->cleanup_sockets();
        delete impl_;
        impl_ = nullptr;
    }
    WSACleanup();
}

DirectTunnelStatus DirectTunnel::get_status() const {
    if (!running_.load() || !impl_) return DirectTunnelStatus{};
    std::lock_guard<std::mutex> lk(impl_->statusMu);
    return impl_->status;
}

std::vector<std::string> DirectTunnel::active_virtual_peer_ips() const {
    std::vector<std::string> ips;
    if (!running_.load() || !impl_) return ips;
    std::lock_guard<std::mutex> lk(impl_->statusMu);
    if (impl_->status.mode == DirectTunnelMode::Guest) {
        ips.push_back("127.10.0.1");
    } else if (impl_->status.mode == DirectTunnelMode::Host) {
        // Já inclui os guests conectados + slots 2..5 para os jogos do Host descobrirem também os amigos que entram depois!
        for (uint8_t slot = 2; slot <= 5; ++slot) {
            ips.push_back(virtual_ip_for_slot(slot));
        }
        for (const auto& p : impl_->status.peers) {
            if (p.slot > 5) ips.push_back(p.virtualIp);
        }
    }
    return ips;
}

}  // namespace sf
