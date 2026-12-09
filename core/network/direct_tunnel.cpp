// O fd_set padrão do MinGW só cabe 64 sockets; cada amigo usa vários (entrada UDP, respostas, streams TCP).
#ifndef FD_SETSIZE
#define FD_SETSIZE 512
#endif

#include "core/network/direct_tunnel.hpp"

#include "core/diagnostics/logger.hpp"
#include "core/network/net_util.hpp"
#include "shared/utf8_util.hpp"

#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <unordered_map>
#include <vector>

#ifndef BCRYPT_ALG_HANDLE_HMAC_FLAG
#define BCRYPT_ALG_HANDLE_HMAC_FLAG 0x00000008
#endif
#ifndef BCRYPT_HASH_REUSABLE_FLAG
#define BCRYPT_HASH_REUSABLE_FLAG 0x00000020
#endif

namespace sf {

namespace {

using net::rd16;
using net::rd32;
using net::rd64;
using net::wr16;
using net::wr32;
using net::wr64;

constexpr uint8_t kProtoVer = kDirectProtoVersion;

constexpr uint32_t kRpcReqMagic  = 0x53464350u;  // "SFCP"
constexpr uint32_t kRpcRespMagic = 0x53464352u;  // "SFCR"

constexpr size_t   kTcpChunkSize       = 1024;
constexpr uint32_t kTcpMaxWindow       = 64;
// Reenvio pelo ping medido do par (RTT + metade + folga), dentro destes limites, dobrando a cada tentativa até o teto.
// Antes era fixo em 75 ms: com ping acima disso tudo era reenviado à toa, e 40 tentativas (3 s) derrubavam a conexão
// num simples soluço do Wi-Fi.
constexpr uint64_t kTcpRtoMinMs        = 100;
constexpr uint64_t kTcpRtoMaxMs        = 1500;
constexpr uint64_t kTcpRtoBackoffCapMs = 3000;
constexpr uint64_t kTcpRttUnknownMs    = 250;
// Maior conteúdo UDP que cabe num pacote do túnel (65507 do UDP - cabeçalho 29 - tag 16 - padding até 16 - 5 do UdpPacket)
constexpr size_t   kMaxUdpPayload      = 65507 - 29 - 16 - 16 - 5;
constexpr size_t   kRxBufSize          = 65536;
constexpr int      kOuterSockBuf       = 1024 * 1024;
constexpr int      kLocalSockBuf       = 256 * 1024;
// Teto do que fica esperando o app local ler; acima disso paramos de confirmar dados novos e o outro
// lado espera (controle de fluxo), em vez de a memória crescer sem limite.
constexpr size_t   kTcpMaxLocalTxBuf   = 4u * 1024u * 1024u;
// Tempo máximo para o connect() local completar antes de recusar o stream.
constexpr uint64_t kTcpConnectTimeoutMs = 10000;
constexpr size_t   kMaxStreamsPerPeer  = 64;
constexpr size_t   kMaxUdpRepliesPerPeer = 64;
constexpr uint64_t kUdpReplyIdleMs     = 15000;
constexpr size_t   kMaxRetiredNonces   = 64;
constexpr uint64_t kPunchIntervalMs    = 300;
constexpr uint64_t kRehelloSilenceMs   = 3000;
constexpr uint64_t kIdleWaitNoPeersMs  = 500;
constexpr uint64_t kIdleWaitPeersMs    = 250;
constexpr uint16_t kSteamPortSpan      = 31;  // gbe/Goldberg move cada instância para a próxima porta (47584, 47585, ...)

// Layout do cabeçalho v3
constexpr size_t kHdrDirOff   = 4;
constexpr size_t kHdrCtrOff   = 5;
constexpr size_t kHdrIvOff    = 13;
constexpr size_t kHdrSize     = 29;
constexpr size_t kTagSize     = 16;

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

// Contador inicial baseado no relógio (unidades de 100 ns desde 1601): um processo reiniciado sempre começa
// acima do último contador que usou, então a janela anti-replay do outro lado nunca precisa ser zerada.
uint64_t initial_tx_counter() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return (uint64_t(ft.dwHighDateTime) << 32) | uint64_t(ft.dwLowDateTime);
}

// Contexto de criptografia aberto uma única vez por sessão (antes era aberto a cada pacote).
// Protegido por mutex: o túnel só cifra na thread de trabalho, mas os helpers públicos podem ser chamados de outras.
class DirectCipher {
public:
    DirectCipher() = default;
    DirectCipher(const DirectCipher&) = delete;
    DirectCipher& operator=(const DirectCipher&) = delete;
    ~DirectCipher() { close(); }

    bool init(const std::array<uint8_t, 32>& encKey, const std::array<uint8_t, 32>& macKey) {
        std::lock_guard<std::mutex> lk(mu_);
        close_locked();
        if (BCryptOpenAlgorithmProvider(&aes_, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) {
            aes_ = nullptr;
            return false;
        }
        if (BCryptSetProperty(aes_, BCRYPT_CHAINING_MODE,
                              reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_CBC)),
                              static_cast<ULONG>(sizeof(BCRYPT_CHAIN_MODE_CBC)), 0) != 0 ||
            BCryptGenerateSymmetricKey(aes_, &key_, nullptr, 0, const_cast<PUCHAR>(encKey.data()), 32, 0) != 0) {
            key_ = nullptr;
            close_locked();
            return false;
        }
        if (BCryptOpenAlgorithmProvider(&hmacAlg_, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0) {
            hmacAlg_ = nullptr;
            close_locked();
            return false;
        }
        if (BCryptCreateHash(hmacAlg_, &hmac_, nullptr, 0, const_cast<PUCHAR>(macKey.data()), 32,
                             BCRYPT_HASH_REUSABLE_FLAG) != 0) {
            hmac_ = nullptr;
            close_locked();
            return false;
        }
        return true;
    }

    bool ready() const { return hmac_ != nullptr && key_ != nullptr; }

    bool seal(uint8_t msgType, uint8_t dir, uint64_t counter, const uint8_t* plain, size_t plainLen,
              std::vector<uint8_t>& out) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!key_ || !hmac_) return false;
        uint8_t iv[16]{};
        if (BCryptGenRandom(nullptr, iv, 16, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return false;
        uint8_t ivWork[16];
        std::memcpy(ivWork, iv, 16);

        uint8_t dummy = 0;
        PUCHAR inPtr = (plain && plainLen > 0) ? const_cast<PUCHAR>(plain) : &dummy;
        // AES-CBC com PKCS#7: o tamanho cifrado é sempre o próximo múltiplo de 16 acima de plainLen
        const size_t cipherLen = (plainLen / 16 + 1) * 16;
        out.resize(kHdrSize + cipherLen + kTagSize);
        out[0] = 'S';
        out[1] = 'F';
        out[2] = kProtoVer;
        out[3] = msgType;
        out[kHdrDirOff] = dir;
        wr64(out.data() + kHdrCtrOff, counter);
        std::memcpy(out.data() + kHdrIvOff, iv, 16);

        ULONG cbOut = 0;
        if (BCryptEncrypt(key_, inPtr, static_cast<ULONG>(plainLen), nullptr, ivWork, 16,
                          out.data() + kHdrSize, static_cast<ULONG>(cipherLen), &cbOut, BCRYPT_BLOCK_PADDING) != 0 ||
            cbOut != cipherLen) {
            return false;
        }
        std::array<uint8_t, 32> tag{};
        if (!mac_locked(out.data(), kHdrSize + cipherLen, tag)) return false;
        std::memcpy(out.data() + kHdrSize + cipherLen, tag.data(), kTagSize);
        return true;
    }

    // Confere só o HMAC (serve para qualquer versão do protocolo: o tag sempre cobre tudo menos os 16 bytes finais)
    bool verify_tag(const uint8_t* pkt, size_t len) {
        std::lock_guard<std::mutex> lk(mu_);
        return verify_locked(pkt, len);
    }

    bool open(const uint8_t* pkt, size_t len, uint8_t& msgType, uint8_t& dir, uint64_t& counter,
              std::vector<uint8_t>& out) {
        if (!pkt || len < kHdrSize + 16 + kTagSize) return false;
        if (pkt[0] != 'S' || pkt[1] != 'F' || pkt[2] != kProtoVer) return false;
        std::lock_guard<std::mutex> lk(mu_);
        if (!key_ || !hmac_) return false;
        if (!verify_locked(pkt, len)) return false;

        const size_t cipherLen = len - kHdrSize - kTagSize;
        if (cipherLen == 0 || (cipherLen % 16) != 0) return false;
        uint8_t ivWork[16];
        std::memcpy(ivWork, pkt + kHdrIvOff, 16);
        out.resize(cipherLen);
        ULONG cbPlain = 0;
        if (BCryptDecrypt(key_, const_cast<PUCHAR>(pkt + kHdrSize), static_cast<ULONG>(cipherLen), nullptr,
                          ivWork, 16, out.data(), static_cast<ULONG>(out.size()), &cbPlain, BCRYPT_BLOCK_PADDING) != 0) {
            return false;
        }
        out.resize(cbPlain);
        msgType = pkt[3];
        dir     = pkt[kHdrDirOff];
        counter = rd64(pkt + kHdrCtrOff);
        return true;
    }

private:
    bool mac_locked(const uint8_t* data, size_t len, std::array<uint8_t, 32>& out) {
        if (BCryptHashData(hmac_, const_cast<PUCHAR>(data), static_cast<ULONG>(len), 0) != 0) return false;
        return BCryptFinishHash(hmac_, out.data(), 32, 0) == 0;
    }

    bool verify_locked(const uint8_t* pkt, size_t len) {
        if (!hmac_ || !pkt || len < 4 + kTagSize) return false;
        const size_t macOff = len - kTagSize;
        std::array<uint8_t, 32> expect{};
        if (!mac_locked(pkt, macOff, expect)) return false;
        uint8_t diff = 0;
        for (size_t i = 0; i < kTagSize; ++i) diff |= static_cast<uint8_t>(expect[i] ^ pkt[macOff + i]);
        return diff == 0;
    }

    void close() {
        std::lock_guard<std::mutex> lk(mu_);
        close_locked();
    }

    void close_locked() {
        if (hmac_)    { BCryptDestroyHash(hmac_);                  hmac_    = nullptr; }
        if (hmacAlg_) { BCryptCloseAlgorithmProvider(hmacAlg_, 0); hmacAlg_ = nullptr; }
        if (key_)     { BCryptDestroyKey(key_);                    key_     = nullptr; }
        if (aes_)     { BCryptCloseAlgorithmProvider(aes_, 0);     aes_     = nullptr; }
    }

    std::mutex         mu_;
    BCRYPT_ALG_HANDLE  aes_     = nullptr;
    BCRYPT_KEY_HANDLE  key_     = nullptr;
    BCRYPT_ALG_HANDLE  hmacAlg_ = nullptr;
    BCRYPT_HASH_HANDLE hmac_    = nullptr;
};

struct EndpointAddr {
    bool         isIpv6 = false;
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

    bool same_as(const EndpointAddr& o) const {
        if (isIpv6 != o.isIpv6) return false;
        if (isIpv6) {
            return v6.sin6_port == o.v6.sin6_port && std::memcmp(&v6.sin6_addr, &o.v6.sin6_addr, 16) == 0;
        }
        return v4.sin_port == o.v4.sin_port && v4.sin_addr.s_addr == o.v4.sin_addr.s_addr;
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
    net::UdpBindOptions opt;
    opt.reuseAddr = allowReuse;
    opt.broadcast = true;
    SOCKET s = net::bind_udp_v4(bindIp, port, opt, outPort);
    if (s != INVALID_SOCKET) net::set_socket_buffers(s, kLocalSockBuf);
    return s;
}

uint64_t stream_key(uint8_t slot, uint32_t sid) {
    return (uint64_t(slot) << 32) | uint64_t(sid);
}

// Renovação do mapeamento UPnP em segundo plano. Fica num objeto compartilhado para que stop() possa
// desistir de esperar (soltar a thread) sem deixar ponteiro pendurado.
struct UpnpKeeper {
    std::mutex              mu;
    std::condition_variable cv;
    bool                    stopReq = false;
    bool                    done    = false;
    UpnpGatewayInfo         info;
    std::string             lanIp;
    uint16_t                internalPort = 0;
    uint16_t                externalPort = 0;
};

constexpr uint64_t kUpnpRenewEveryMs   = 30ull * 60ull * 1000ull;
constexpr int      kUpnpLeaseSec       = 3600;
constexpr int      kUpnpRequestBudget  = 1500;  // ms por requisição HTTP ao roteador
constexpr int      kStopWaitUpnpMs     = 2000;  // stop() nunca espera mais que isso pela remoção do mapeamento

void upnp_keeper_thread(std::shared_ptr<UpnpKeeper> k) {
    WSADATA wsa{};
    const bool wsaOk = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    {
        std::unique_lock<std::mutex> lk(k->mu);
        while (!k->stopReq) {
            if (k->cv.wait_for(lk, std::chrono::milliseconds(kUpnpRenewEveryMs), [&] { return k->stopReq; })) break;
            lk.unlock();
            const bool ok = DirectNat::upnp_add_mapping(k->info, k->lanIp, k->internalPort, k->externalPort,
                                                        kUpnpLeaseSec, kUpnpRequestBudget);
            Logger::instance().info("DirectNet", ok ? "Mapeamento UPnP renovado (lease de 1 h)."
                                                    : "Falha ao renovar o mapeamento UPnP (o roteador não respondeu).");
            lk.lock();
        }
    }
    DirectNat::upnp_delete_mapping(k->info, k->externalPort, kUpnpRequestBudget);
    if (wsaOk) WSACleanup();
    std::lock_guard<std::mutex> lk(k->mu);
    k->done = true;
    k->cv.notify_all();
}

}  // namespace

DirectReplayWindow::Verdict DirectReplayWindow::check_and_update(uint64_t counter) {
    auto bit_of = [](uint64_t c) -> std::pair<size_t, uint64_t> {
        const uint64_t idx = c % kSize;
        return {static_cast<size_t>(idx / 64), 1ull << (idx % 64)};
    };
    if (!initialized) {
        initialized = true;
        maxSeen     = counter;
        ring.fill(0);
        const auto [w, b] = bit_of(counter);
        ring[w] |= b;
        return Verdict::AcceptNewMax;
    }
    if (counter > maxSeen) {
        // Avança a janela limpando as posições dos contadores pulados (maxSeen+1 .. counter)
        const uint64_t shift = counter - maxSeen;
        if (shift >= kSize) {
            ring.fill(0);
        } else {
            for (uint64_t c = maxSeen + 1; c <= counter; ++c) {
                const auto [w, b] = bit_of(c);
                ring[w] &= ~b;
            }
        }
        maxSeen = counter;
        const auto [w, b] = bit_of(counter);
        ring[w] |= b;
        return Verdict::AcceptNewMax;
    }
    if (maxSeen - counter >= kSize) return Verdict::Reject;
    const auto [w, b] = bit_of(counter);
    if (ring[w] & b) return Verdict::Reject;
    ring[w] |= b;
    return Verdict::AcceptOld;
}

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

bool direct_crypto_seal_ex(const std::array<uint8_t, 32>& encKey,
                           const std::array<uint8_t, 32>& macKey,
                           uint8_t msgType,
                           uint8_t direction,
                           uint64_t counter,
                           const uint8_t* plain,
                           size_t plainLen,
                           std::vector<uint8_t>& outPacket) {
    DirectCipher c;
    return c.init(encKey, macKey) && c.seal(msgType, direction, counter, plain, plainLen, outPacket);
}

bool direct_crypto_open_ex(const std::array<uint8_t, 32>& encKey,
                           const std::array<uint8_t, 32>& macKey,
                           const uint8_t* packet,
                           size_t packetLen,
                           uint8_t& outMsgType,
                           uint8_t& outDirection,
                           uint64_t& outCounter,
                           std::vector<uint8_t>& outPlain) {
    if (!packet || packetLen < kHdrSize + 16 + kTagSize) return false;
    DirectCipher c;
    return c.init(encKey, macKey) && c.open(packet, packetLen, outMsgType, outDirection, outCounter, outPlain);
}

bool direct_crypto_seal(const std::array<uint8_t, 32>& encKey,
                        const std::array<uint8_t, 32>& macKey,
                        uint8_t msgType,
                        const uint8_t* plain,
                        size_t plainLen,
                        std::vector<uint8_t>& outPacket) {
    return direct_crypto_seal_ex(encKey, macKey, msgType, 0, 0, plain, plainLen, outPacket);
}

bool direct_crypto_open(const std::array<uint8_t, 32>& encKey,
                        const std::array<uint8_t, 32>& macKey,
                        const uint8_t* packet,
                        size_t packetLen,
                        uint8_t& outMsgType,
                        std::vector<uint8_t>& outPlain) {
    uint8_t dir = 0;
    uint64_t ctr = 0;
    return direct_crypto_open_ex(encKey, macKey, packet, packetLen, outMsgType, dir, ctr, outPlain);
}

struct DirectTunnel::Impl {
    struct Peer {
        uint8_t            slot          = 0;
        uint32_t           clientNonce   = 0;
        EndpointAddr       ep{};
        bool               connected     = false;
        int                rttMs         = -1;
        uint64_t           lastRxMs      = 0;
        uint64_t           lastPingMs    = 0;
        uint64_t           rxPkts        = 0;
        uint64_t           txPkts        = 0;
        DirectReplayWindow rx;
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
        bool        isStatic   = false;  // Encaminhadores fixos do Guest (Photon/jogo) nunca são removidos por expiração
    };

    struct PendingChunk {
        std::vector<uint8_t> data;
        uint64_t             lastSentMs = 0;
        uint64_t             nextDueMs  = 0;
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
        // Confiabilidade da abertura e do fechamento (os pacotes de controle também se perdem na internet)
        bool                                 isOpener        = false;  // este lado mandou o TcpOpen
        uint16_t                             targetPort      = 0;      // porta pedida no TcpOpen
        uint64_t                             openSentMs      = 0;
        int                                  openRetries     = 0;
        uint64_t                             createdMs       = 0;
        uint64_t                             closeSentMs     = 0;
        int                                  closeRetries    = 0;
        bool                                 closeAcked      = false;
        bool                                 localShutdown   = false;
        uint64_t                             lastProgressMs  = 0;      // último ACK novo / confirmação recebida
    };

    DirectTunnelMode   mode = DirectTunnelMode::Stopped;
    DirectTunnelConfig cfg{};
    DirectInvite       guestInvite{};
    uint32_t           myClientNonce = 0;

    std::array<uint8_t, 32> encKey{};
    std::array<uint8_t, 32> macKey{};
    DirectCipher            cipher;
    uint64_t                txCounter = 0;
    uint8_t                 myDir     = kDirectDirFromHost;
    DirectReplayWindow      guestHostRx;  // Guest: janela do Host (um único remetente legítimo)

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
    std::deque<std::pair<uint32_t, uint64_t>>     retiredNonces;  // Host: nonces de pares expirados + último contador
    std::vector<UdpProxy>                         guestUdpProxies;
    std::unordered_map<uint16_t, sockaddr_in>     guestClientAddrBySrcPort;
    std::unordered_map<uint16_t, size_t>          guestProxyIdxBySrcPort;
    std::map<uint32_t, HostUdpReplySock>          hostUdpReplies;  // chave = (slot << 16) | guestSrcPort

    std::vector<TcpForwarder>                     tcpForwarders;
    std::map<uint64_t, TcpStream>                 tcpStreams;      // chave = (slot << 32) | sid
    // Streams fechados há pouco (chave -> quando): uma cópia atrasada do TcpOpen não pode abrir uma conexão fantasma
    std::map<uint64_t, uint64_t>                  recentlyClosed;
    std::vector<uint8_t>                          rxScratch = std::vector<uint8_t>(kRxBufSize);
    uint32_t                                      nextStreamSeq = 1;

    std::shared_ptr<UpnpKeeper> upnpKeeper;
    std::thread                 upnpThread;

    mutable std::mutex statusMu;
    DirectTunnelStatus status;
    std::mutex         cmdMu;
    std::vector<EndpointAddr> pendingPunchAdds;
    std::vector<uint16_t>     pendingGamePorts;
    std::set<uint16_t>        dynamicPorts;  // Protegido por cmdMu: vale na hora, mesmo antes da thread aplicar os sockets

    uint64_t lastFullLogMs = 0;

    // ---------- Portas anunciadas ----------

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

    void set_problem(const std::string& msg) {
        std::lock_guard<std::mutex> lk(statusMu);
        status.problemMessage = msg;
    }

    void bump_refused_port() {
        std::lock_guard<std::mutex> lk(statusMu);
        ++status.refusedPortPkts;
    }

    // ---------- Envio ----------

    bool send_raw_encrypted(const EndpointAddr& ep, uint8_t msgType, const uint8_t* plain, size_t plainLen) {
        std::vector<uint8_t> pkt;
        if (!cipher.seal(msgType, myDir, ++txCounter, plain, plainLen, pkt)) return false;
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

    void send_hello(const EndpointAddr& ep, uint32_t nonce, uint16_t offset) {
        uint8_t hello[10]{};
        wr32(hello, direct_msg::HelloMagic);
        wr32(hello + 4, nonce);
        wr16(hello + 8, offset);
        send_raw_encrypted(ep, direct_msg::PunchHello, hello, sizeof(hello));
    }

    void send_ping(uint8_t slot, uint64_t nowMs) {
        uint8_t ping[8]{};
        wr64(ping, nowMs);
        send_to_peer(slot, direct_msg::Ping, ping, sizeof(ping));
    }

    void send_open_ack(uint8_t slot, uint32_t sid, bool ok) {
        uint8_t ack[5]{};
        wr32(ack, sid);
        ack[4] = ok ? 1 : 0;
        send_to_peer(slot, direct_msg::TcpOpenAck, ack, sizeof(ack));
    }

    void send_tcp_chunk(TcpStream& st, uint32_t seq, const std::vector<uint8_t>& data) {
        std::vector<uint8_t> pkt(8 + data.size());
        wr32(pkt.data(), st.streamId);
        wr32(pkt.data() + 4, seq);
        if (!data.empty()) std::memcpy(pkt.data() + 8, data.data(), data.size());
        send_to_peer(st.peerSlot, direct_msg::TcpData, pkt.data(), pkt.size());
    }

    void send_tcp_ack(uint8_t peerSlot, uint32_t streamId, uint32_t nextExpectedSeq) {
        uint8_t pkt[8]{};
        wr32(pkt, streamId);
        wr32(pkt + 4, nextExpectedSeq);
        send_to_peer(peerSlot, direct_msg::TcpAck, pkt, sizeof(pkt));
    }

    void send_tcp_close(uint8_t peerSlot, uint32_t streamId, uint32_t finalSeq) {
        uint8_t pkt[8]{};
        wr32(pkt, streamId);
        wr32(pkt + 4, finalSeq);
        send_to_peer(peerSlot, direct_msg::TcpClose, pkt, sizeof(pkt));
    }

    void send_tcp_close_ack(uint8_t peerSlot, uint32_t streamId) {
        uint8_t pkt[4]{};
        wr32(pkt, streamId);
        send_to_peer(peerSlot, direct_msg::TcpCloseAck, pkt, sizeof(pkt));
    }

    void send_tcp_open(const TcpStream& st) {
        uint8_t openPkt[6]{};
        wr32(openPkt, st.streamId);
        wr16(openPkt + 4, st.targetPort);
        send_to_peer(st.peerSlot, direct_msg::TcpOpen, openPkt, sizeof(openPkt));
    }

    // Tempo de reenvio pelo ping medido do par, dobrando a cada tentativa (até o teto)
    uint64_t rto_for(uint8_t slot, int retries) const {
        uint64_t base = kTcpRttUnknownMs;
        auto it = peers.find(slot);
        if (it != peers.end() && it->second.rttMs >= 0) {
            const uint64_t rtt = static_cast<uint64_t>(it->second.rttMs);
            base = rtt + rtt / 2 + 40;
        }
        base = std::clamp(base, kTcpRtoMinMs, kTcpRtoMaxMs);
        const uint64_t v = base << std::min(retries, 5);
        return std::min(v, std::max(base, kTcpRtoBackoffCapMs));
    }

    // ---------- Recursos locais ----------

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
                                  uint8_t targetSlot, uint16_t remotePort, bool isStatic = false) {
        for (const auto& tf : tcpForwarders) {
            if (tf.bindIp == bindIp && tf.targetSlot == targetSlot && tf.remotePort == remotePort &&
                (requestedLocalPort == 0 || tf.localPort == requestedLocalPort)) {
                return tf.localPort;
            }
        }
        uint16_t actualPort = 0;
        SOCKET ls = net::bind_tcp_listener_v4(bindIp, requestedLocalPort, 16, &actualPort);
        if (ls == INVALID_SOCKET || actualPort == 0) return 0;
        tcpForwarders.push_back(TcpForwarder{ls, actualPort, targetSlot, remotePort, bindIp, isStatic});
        return actualPort;
    }

    void close_stream(TcpStream& st) {
        if (st.sock != INVALID_SOCKET) {
            closesocket(st.sock);
            st.sock = INVALID_SOCKET;
        }
        recentlyClosed[stream_key(st.peerSlot, st.streamId)] = GetTickCount64();
    }

    size_t stream_count_for_slot(uint8_t slot) const {
        size_t n = 0;
        for (const auto& [k, st] : tcpStreams) {
            if (st.peerSlot == slot) ++n;
        }
        return n;
    }

    // Fecha tudo o que pertence a um slot (streams, respostas UDP, encaminhadores dinâmicos, sockets de entrada)
    void release_slot_resources(uint8_t slot) {
        for (auto it = tcpStreams.begin(); it != tcpStreams.end(); ) {
            if (it->second.peerSlot == slot) {
                close_stream(it->second);
                it = tcpStreams.erase(it);
            } else {
                ++it;
            }
        }
        // Quem ocupar este slot depois recomeça a numerar os streams do 1
        for (auto it = recentlyClosed.begin(); it != recentlyClosed.end(); ) {
            if (static_cast<uint8_t>(it->first >> 32) == slot) {
                it = recentlyClosed.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = hostUdpReplies.begin(); it != hostUdpReplies.end(); ) {
            if (it->second.peerSlot == slot) {
                if (it->second.sock != INVALID_SOCKET) closesocket(it->second.sock);
                it = hostUdpReplies.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = tcpForwarders.begin(); it != tcpForwarders.end(); ) {
            if (it->targetSlot == slot && !it->isStatic) {
                if (it->listenSock != INVALID_SOCKET) closesocket(it->listenSock);
                it = tcpForwarders.erase(it);
            } else {
                ++it;
            }
        }
        auto pit = peers.find(slot);
        if (pit != peers.end()) {
            for (auto& kv : pit->second.hostIngressUdp) {
                if (kv.first != INVALID_SOCKET) closesocket(kv.first);
            }
            pit->second.hostIngressUdp.clear();
        }
    }

    // Host: remove o par, libera o slot e lembra o nonce para recusar replays do HELLO antigo
    void expire_host_peer(uint8_t slot, const std::string& reason) {
        auto it = peers.find(slot);
        if (it == peers.end()) return;
        const uint32_t nonce = it->second.clientNonce;
        const uint64_t maxCtr = it->second.rx.maxSeen;
        release_slot_resources(slot);
        Logger::instance().info("DirectNet", "Amigo " + DirectTunnel::virtual_ip_for_slot(slot) + " (" +
                                                 it->second.ep.to_string() + ") saiu da sessão: " + reason);
        peers.erase(it);
        retiredNonces.emplace_back(nonce, maxCtr);
        while (retiredNonces.size() > kMaxRetiredNonces) retiredNonces.pop_front();
        std::lock_guard<std::mutex> lk(statusMu);
        ++status.peersExpired;
    }

    // ---------- Pacotes externos ----------

    void handle_outer_packet(const EndpointAddr& from, const uint8_t* raw, int len, uint64_t nowMs) {
        if (len <= 0) return;
        const size_t ulen = static_cast<size_t>(len);
        uint8_t  msgType = 0;
        uint8_t  dir     = 0;
        uint64_t ctr     = 0;
        std::vector<uint8_t> plain;
        if (!cipher.open(raw, ulen, msgType, dir, ctr, plain)) {
            // Pacote autêntico (mesma chave) mas de outra versão do protocolo: avisa com uma mensagem clara
            if (ulen >= 4 + kTagSize && raw[0] == 'S' && raw[1] == 'F' && raw[2] != kProtoVer && raw[2] < 16 &&
                cipher.verify_tag(raw, ulen)) {
                set_problem("O outro PC está usando uma versão diferente do SplitForge (protocolo v" +
                            std::to_string(raw[2]) + ", este PC usa v" + std::to_string(kProtoVer) +
                            "). Atualizem os dois PCs para a mesma versão e gerem um convite novo.");
            }
            std::lock_guard<std::mutex> lk(statusMu);
            ++status.droppedAuthPkts;
            return;
        }
        // Recusa pacotes refletidos (o nosso próprio pacote devolvido por alguém) e Guest falando com Guest
        const uint8_t expectDir = (mode == DirectTunnelMode::Host) ? kDirectDirFromGuest : kDirectDirFromHost;
        if (dir != expectDir) {
            std::lock_guard<std::mutex> lk(statusMu);
            ++status.droppedAuthPkts;
            return;
        }
        {
            std::lock_guard<std::mutex> lk(statusMu);
            ++status.encryptedRxPkts;
        }
        if (mode == DirectTunnelMode::Host) {
            handle_host_packet(from, msgType, ctr, plain, nowMs);
        } else {
            handle_guest_packet(from, msgType, ctr, plain, nowMs);
        }
    }

    void count_replay() {
        std::lock_guard<std::mutex> lk(statusMu);
        ++status.droppedReplayPkts;
    }

    Peer* find_peer_by_ep(const EndpointAddr& from) {
        for (auto& [s, p] : peers) {
            if (p.connected && p.ep.same_as(from)) return &p;
        }
        return nullptr;
    }

    void handle_host_packet(const EndpointAddr& from, uint8_t msgType, uint64_t ctr,
                            const std::vector<uint8_t>& plain, uint64_t nowMs) {
        if (msgType == direct_msg::PunchHello) {
            if (plain.size() < 10 || rd32(plain.data()) != direct_msg::HelloMagic) return;
            const uint32_t cNonce = rd32(plain.data() + 4);
            if (cNonce == 0) return;  // Só o Host usa nonce 0 (rajadas de hole punch)

            Peer* peer = nullptr;
            for (auto& [k, p] : peers) {
                if (p.clientNonce == cNonce) {
                    peer = &p;
                    break;
                }
            }

            if (peer) {
                const auto v = peer->rx.check_and_update(ctr);
                if (v == DirectReplayWindow::Verdict::Reject) {
                    count_replay();
                    return;
                }
                // Só troca o endpoint com um contador maior que o último visto (replay antigo nunca sequestra o par)
                if (v == DirectReplayWindow::Verdict::AcceptNewMax && !peer->ep.same_as(from)) {
                    Logger::instance().info("DirectNet", "Amigo " + DirectTunnel::virtual_ip_for_slot(peer->slot) +
                                                             " mudou de endereço: " + peer->ep.to_string() + " -> " +
                                                             from.to_string());
                    peer->ep = from;
                }
                peer->lastRxMs = nowMs;
                ++peer->rxPkts;
            } else {
                for (const auto& rn : retiredNonces) {
                    if (rn.first == cNonce && ctr <= rn.second) {
                        count_replay();
                        return;
                    }
                }
                // Um HELLO novo vindo do endereço de outro par só o substitui se for mais recente que tudo o que ele mandou
                std::vector<uint8_t> takeover;
                for (auto& [s, p] : peers) {
                    if (p.ep.same_as(from)) {
                        if (ctr <= p.rx.maxSeen) {
                            count_replay();
                            return;
                        }
                        takeover.push_back(s);
                    }
                }
                for (uint8_t s : takeover) expire_host_peer(s, "substituído por uma nova conexão do mesmo endereço");

                uint8_t slot = 0;
                for (uint8_t s = 2; s <= 9; ++s) {
                    if (peers.find(s) == peers.end()) {
                        slot = s;
                        break;
                    }
                }
                if (slot == 0) {
                    if (nowMs - lastFullLogMs > 5000) {
                        lastFullLogMs = nowMs;
                        Logger::instance().warn("DirectNet", "Sala cheia (8 amigos); HELLO recusado de " + from.to_string());
                    }
                    set_problem("Sala cheia: já há 8 amigos conectados. Um novo amigo tentou entrar e foi recusado.");
                    return;
                }
                Peer& np = peers[slot];
                np.slot        = slot;
                np.clientNonce = cNonce;
                np.ep          = from;
                np.connected   = true;
                np.lastRxMs    = nowMs;
                np.lastPingMs  = nowMs;
                np.rx.check_and_update(ctr);
                ++np.rxPkts;

                ensure_host_peer_udp_ingress(np, cfg.steamPort);
                if (cfg.gamePort != 0) {
                    ensure_host_peer_udp_ingress(np, cfg.gamePort);
                    ensure_host_peer_udp_ingress(np, static_cast<uint16_t>(cfg.gamePort + 1));
                    ensure_host_peer_udp_ingress(np, static_cast<uint16_t>(cfg.gamePort + 2));
                }
                {
                    std::lock_guard<std::mutex> lk(cmdMu);
                    for (uint16_t gp : dynamicPorts) ensure_host_peer_udp_ingress(np, gp);
                }
                peer = &np;
                {
                    // Um amigo entrou: avisos antigos do anfitrião (sala cheia, versão diferente) não valem mais
                    std::lock_guard<std::mutex> lk(statusMu);
                    status.problemMessage.clear();
                }
                Logger::instance().info("DirectNet", "Amigo conectado direto (sem VPN) como " +
                                                         DirectTunnel::virtual_ip_for_slot(slot) + " vindo de " +
                                                         from.to_string());
            }

            uint8_t ack[11]{};
            wr32(ack, cNonce);
            ack[4] = peer->slot;
            wr16(ack + 5, cfg.steamPort);
            wr16(ack + 7, cfg.photonNamePort);
            wr16(ack + 9, cfg.gamePort);
            send_to_peer(peer->slot, direct_msg::PunchAck, ack, sizeof(ack));
            return;
        }

        Peer* peer = find_peer_by_ep(from);
        if (!peer) return;
        if (peer->rx.check_and_update(ctr) == DirectReplayWindow::Verdict::Reject) {
            count_replay();
            return;
        }
        peer->lastRxMs = nowMs;
        ++peer->rxPkts;
        dispatch_session_packet(peer->slot, msgType, plain, nowMs);
    }

    void handle_guest_packet(const EndpointAddr& from, uint8_t msgType, uint64_t ctr,
                             const std::vector<uint8_t>& plain, uint64_t nowMs) {
        const auto v = guestHostRx.check_and_update(ctr);
        if (v == DirectReplayWindow::Verdict::Reject) {
            count_replay();
            return;
        }

        if (msgType == direct_msg::PunchHello) {
            // O Host mandou um pacote de Hole-Punch simultâneo -> responde HELLO na hora para furar de volta!
            if (plain.size() >= 10 && rd32(plain.data()) == direct_msg::HelloMagic) {
                send_hello(from, myClientNonce, static_cast<uint16_t>(guestInvite.accountOffset));
            }
            return;
        }

        if (msgType == direct_msg::PunchAck) {
            if (plain.size() < 11) return;
            if (rd32(plain.data()) != myClientNonce) return;
            const uint8_t assignedSlot = plain[4];
            if (assignedSlot < 2 || assignedSlot > 9) return;

            Peer& hostPeer = peers[1];
            const bool firstConnect = !hostPeer.connected;
            hostPeer.slot = 1;
            if (firstConnect || v == DirectReplayWindow::Verdict::AcceptNewMax) hostPeer.ep = from;
            hostPeer.connected  = true;
            hostPeer.lastRxMs   = nowMs;
            ++hostPeer.rxPkts;

            {
                std::lock_guard<std::mutex> lk(statusMu);
                status.connected       = true;
                status.hostLost        = false;
                status.localSlot       = assignedSlot;
                status.activeTransport = from.isIpv6 ? "IPv6 Direto (Sem VPN)" : "IPv4 Direto (Sem VPN)";
                status.problemMessage.clear();
            }

            if (firstConnect) {
                // Manda um PING imediatamente para a UI mostrar o RTT exato logo de cara
                hostPeer.lastPingMs = nowMs;
                send_ping(1, nowMs);
                Logger::instance().info("DirectNet", "Conectado direto ao PC do Host " + from.to_string() +
                                                         " (IP virtual " +
                                                         DirectTunnel::virtual_ip_for_slot(assignedSlot) + ", sem VPN).");
            }
            return;
        }

        auto it = peers.find(1);
        if (it == peers.end() || !it->second.connected) return;
        Peer& hostPeer = it->second;
        if (v == DirectReplayWindow::Verdict::AcceptNewMax && !hostPeer.ep.same_as(from)) {
            hostPeer.ep = from;  // O Host mudou de endereço (roaming); só aceito com contador novo
        }
        hostPeer.lastRxMs = nowMs;
        ++hostPeer.rxPkts;
        dispatch_session_packet(1, msgType, plain, nowMs);
    }

    // Mensagens de sessão (ping, UDP e TCP) já autenticadas e atribuídas ao slot senderSlot
    void dispatch_session_packet(uint8_t senderSlot, uint8_t msgType, const std::vector<uint8_t>& plain, uint64_t nowMs) {
        if (msgType == direct_msg::Ping && plain.size() >= 8) {
            send_to_peer(senderSlot, direct_msg::Pong, plain.data(), 8);
            return;
        }
        if (msgType == direct_msg::Pong && plain.size() >= 8) {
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
        if (msgType == direct_msg::UdpPacket && plain.size() >= 5) {
            handle_udp_packet(senderSlot, plain, nowMs);
            return;
        }
        if (msgType == direct_msg::TcpOpen && plain.size() >= 6) {
            handle_tcp_open(senderSlot, rd32(plain.data()), rd16(plain.data() + 4), nowMs);
            return;
        }
        if (msgType < direct_msg::TcpOpenAck || msgType > direct_msg::TcpCloseAck) return;
        if (plain.size() < 4) return;

        // Ack/Data/Close: o stream precisa existir E pertencer a quem mandou (a chave já inclui o slot)
        const uint32_t sid = rd32(plain.data());
        auto it = tcpStreams.find(stream_key(senderSlot, sid));
        if (it == tcpStreams.end() || it->second.peerSlot != senderSlot) {
            // Fechamento de um stream que já saiu daqui (o ACK anterior se perdeu): confirma de novo para o outro
            // lado parar de reenviar
            if (msgType == direct_msg::TcpClose && plain.size() >= 8) send_tcp_close_ack(senderSlot, sid);
            if ((msgType == direct_msg::TcpData || msgType == direct_msg::TcpAck) && plain.size() >= 8) {
                if (recentlyClosed.count(stream_key(senderSlot, sid)) != 0) {
                    // Stream que terminou bem aqui: tudo já foi recebido, então confirma (os ACKs finais se perderam)
                    if (msgType == direct_msg::TcpData) send_tcp_ack(senderSlot, sid, rd32(plain.data() + 4) + 1);
                } else {
                    // Stream que não existe deste lado (o reset anterior se perdeu, ou o par voltou depois de cair):
                    // manda o reset de novo para o outro lado não ficar com uma conexão fantasma ocupando vaga
                    send_open_ack(senderSlot, sid, false);
                }
            }
            return;
        }
        TcpStream& st = it->second;

        if (msgType == direct_msg::TcpCloseAck) {
            st.closeAcked     = true;
            st.lastProgressMs = nowMs;
            return;
        }
        if (plain.size() < 5) return;
        if (msgType == direct_msg::TcpOpenAck) {
            if (plain[4] != 0) {
                st.remoteReady    = true;
                st.lastActivityMs = nowMs;
                st.lastProgressMs = nowMs;
            } else {
                // Recusa da abertura ou "reset" de um stream aberto (o outro lado perdeu a conexão local)
                close_stream(st);
                tcpStreams.erase(it);
            }
            return;
        }
        if (plain.size() < 8) return;
        const uint32_t v32 = rd32(plain.data() + 4);

        if (msgType == direct_msg::TcpData) {
            st.lastActivityMs = nowMs;
            if (st.isOpener && !st.remoteReady) {
                // Dados do outro lado provam que ele abriu o stream (a confirmação de abertura se perdeu)
                st.remoteReady    = true;
                st.lastProgressMs = nowMs;
            }
            const uint32_t seq = v32;
            if (seq >= st.nextRecvSeq && (seq - st.nextRecvSeq) < (kTcpMaxWindow * 4u) &&
                st.reorderBuf.size() < 128u && st.reorderBuf.find(seq) == st.reorderBuf.end()) {
                st.reorderBuf[seq].assign(plain.begin() + 8, plain.end());
            }
            drain_reorder(st);
            send_tcp_ack(st.peerSlot, sid, st.nextRecvSeq);
            return;
        }
        if (msgType == direct_msg::TcpAck) {
            st.lastActivityMs = nowMs;
            // Mesmo um ACK repetido prova que o outro lado está vivo (o app de lá só parou de ler, ex. tela de
            // carregamento): isso não é travamento do túnel
            st.lastProgressMs = nowMs;
            const uint32_t ack = v32;
            if (ack > st.ackedSeq && ack <= st.nextSendSeq) {
                st.ackedSeq       = ack;
                st.lastProgressMs = nowMs;
                while (!st.inFlight.empty() && st.inFlight.begin()->first < ack) {
                    st.inFlight.erase(st.inFlight.begin());
                }
            }
            return;
        }
        if (msgType == direct_msg::TcpClose) {
            st.remoteClosed   = true;
            st.remoteFinalSeq = v32;
            st.lastActivityMs = nowMs;
            send_tcp_close_ack(senderSlot, sid);
        }
    }

    void handle_udp_packet(uint8_t senderSlot, const std::vector<uint8_t>& plain, uint64_t nowMs) {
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
                // Limita os sockets de resposta por amigo: descarta o menos usado quando passa do teto
                size_t count = 0;
                auto oldest = hostUdpReplies.end();
                for (auto rit = hostUdpReplies.begin(); rit != hostUdpReplies.end(); ++rit) {
                    if (rit->second.peerSlot != senderSlot) continue;
                    ++count;
                    if (oldest == hostUdpReplies.end() || rit->second.lastUsedMs < oldest->second.lastUsedMs) oldest = rit;
                }
                if (count >= kMaxUdpRepliesPerPeer && oldest != hostUdpReplies.end()) {
                    if (oldest->second.sock != INVALID_SOCKET) closesocket(oldest->second.sock);
                    hostUdpReplies.erase(oldest);
                }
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
                // Descoberta LAN da Steam vinda do Host -> entrega A PARTIR DE 127.10.0.1 para o Convidado aprender o IP virtual do Host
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
        std::lock_guard<std::mutex> lk(statusMu);
        ++status.udpRelayed;
    }

    void handle_tcp_open(uint8_t senderSlot, uint32_t sid, uint16_t targetPort, uint64_t nowMs) {
        // Quem abre o stream marca o bit 31: Host usa 1, Guest usa 0. Assim os ids dos dois lados nunca colidem.
        const bool sidFromHost = (sid & 0x80000000u) != 0;
        const bool expectHostSid = (mode == DirectTunnelMode::Guest);
        const uint64_t key = stream_key(senderSlot, sid);
        if (sid != 0 && sidFromHost == expectHostSid) {
            auto existing = tcpStreams.find(key);
            if (existing != tcpStreams.end() && !existing->second.isOpener &&
                existing->second.targetPort == targetPort) {
                // O outro lado repetiu a abertura porque a nossa confirmação se perdeu: confirma de novo
                if (!existing->second.localConnecting) send_open_ack(senderSlot, sid, true);
                return;
            }
            if (existing == tcpStreams.end() && recentlyClosed.count(key) != 0) {
                send_open_ack(senderSlot, sid, false);  // cópia atrasada de um stream que já terminou
                return;
            }
        }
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
            send_open_ack(senderSlot, sid, false);
            return;
        }
        if (stream_count_for_slot(senderSlot) >= kMaxStreamsPerPeer) {
            bump_refused_port();
            send_open_ack(senderSlot, sid, false);
            return;
        }

        SOCKET cs = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        bool ok = false;
        bool connecting = false;
        if (cs != INVALID_SOCKET) {
            net::set_nonblocking(cs);
            net::set_tcp_nodelay(cs);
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
                st.targetPort      = targetPort;
                st.createdMs       = nowMs;
                st.lastProgressMs  = nowMs;
                st.lastActivityMs  = nowMs;
                connecting         = st.localConnecting;
                tcpStreams.emplace(key, std::move(st));
                ok = true;
                std::lock_guard<std::mutex> lk(statusMu);
                ++status.tcpStreamsOpened;
            } else {
                closesocket(cs);
            }
        }
        if (!ok) {
            send_open_ack(senderSlot, sid, false);
        } else if (!connecting) {
            send_open_ack(senderSlot, sid, true);
        }
    }

    // ---------- RPC local do hook ----------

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

        auto pit = peers.find(targetSlot);
        if (op == 1 && targetPort != 0 && pit != peers.end() && pit->second.connected) {
            const uint16_t relayPort = ensure_tcp_forwarder("127.0.0.1", 0, targetSlot, targetPort);
            if (relayPort != 0) {
                resp[4] = 1;
                wr16(resp + 6, relayPort);
            }
        }
        sendto(ctrlSock, reinterpret_cast<const char*>(resp), sizeof(resp), 0,
               reinterpret_cast<const sockaddr*>(&from), fromLen);
    }

    // ---------- Laço da thread ----------

    void drain_commands(uint64_t nowMs) {
        std::lock_guard<std::mutex> lk(cmdMu);
        if (!pendingPunchAdds.empty()) {
            for (const auto& ep : pendingPunchAdds) punchTargets.push_back(ep);
            pendingPunchAdds.clear();
            punchUntilMs = nowMs + 30000;
            lastPunchMs  = 0;
        }
        for (uint16_t gp : pendingGamePorts) {
            if (mode == DirectTunnelMode::Host) {
                for (auto& [slot, p] : peers) ensure_host_peer_udp_ingress(p, gp);
            } else {
                ensure_guest_udp_proxy("127.10.0.1", gp, gp, 0x00u);
                if (cfg.bindLocalhostGameProxy) ensure_guest_udp_proxy("127.0.0.1", gp, gp, 0x00u);
                ensure_tcp_forwarder("127.10.0.1", gp, 1, gp, true);
            }
        }
        pendingGamePorts.clear();
    }

    void periodic(uint64_t nowMs) {
        if (mode == DirectTunnelMode::Host) {
            // Rajadas de Hole-Punch de saída para os códigos de retorno SFP de Convidados colados
            if (!punchTargets.empty() && nowMs < punchUntilMs && (nowMs - lastPunchMs >= kPunchIntervalMs)) {
                lastPunchMs = nowMs;
                for (const auto& ep : punchTargets) send_hello(ep, 0u, 0u);
            }
            // Expira convidados em silêncio e libera o slot (antes nunca expiravam e os slots 2..9 acabavam)
            std::vector<uint8_t> dead;
            for (auto& [slot, p] : peers) {
                if (nowMs - p.lastRxMs > cfg.peerTimeoutMs) dead.push_back(slot);
            }
            for (uint8_t s : dead) {
                expire_host_peer(s, "sem resposta há " + std::to_string(cfg.peerTimeoutMs / 1000) + " s");
            }
            // Sockets de resposta UDP sem tráfego
            for (auto it = hostUdpReplies.begin(); it != hostUdpReplies.end(); ) {
                if (nowMs - it->second.lastUsedMs > kUdpReplyIdleMs) {
                    if (it->second.sock != INVALID_SOCKET) closesocket(it->second.sock);
                    it = hostUdpReplies.erase(it);
                } else {
                    ++it;
                }
            }
            // PING de keepalive: mantém sessões ativas vivas e mede o RTT
            for (auto& [slot, p] : peers) {
                if (p.connected && nowMs - p.lastPingMs >= cfg.keepaliveMs) {
                    p.lastPingMs = nowMs;
                    send_ping(slot, nowMs);
                }
            }
        } else {
            auto hostIt = peers.find(1);
            bool isConnected = (hostIt != peers.end() && hostIt->second.connected);
            if (isConnected && nowMs - hostIt->second.lastRxMs > cfg.peerTimeoutMs) {
                // O Host sumiu: marca a desconexão (a UI lê status.connected/hostLost) e volta a mandar HELLO
                Logger::instance().warn("DirectNet", "Host " + hostIt->second.ep.to_string() + " sem resposta há " +
                                                         std::to_string(cfg.peerTimeoutMs / 1000) +
                                                         " s; tentando reconectar.");
                release_slot_resources(1);
                peers.erase(hostIt);
                isConnected = false;
                {
                    std::lock_guard<std::mutex> lk(statusMu);
                    status.connected = false;
                    status.hostLost  = true;
                    status.rttMs     = -1;
                    status.activeTransport.clear();
                    ++status.peersExpired;
                    status.problemMessage = "A conexão com o Host caiu (sem resposta há " +
                                            std::to_string(cfg.peerTimeoutMs / 1000) +
                                            " s). Tentando reconectar...";
                }
                lastPunchMs = 0;
            }
            if (!isConnected) {
                if (nowMs - lastPunchMs >= kPunchIntervalMs) {
                    lastPunchMs = nowMs;
                    for (const auto& ep : punchTargets) {
                        send_hello(ep, myClientNonce, static_cast<uint16_t>(guestInvite.accountOffset));
                    }
                }
            } else {
                Peer& hp = hostIt->second;
                if (nowMs - hp.lastPingMs >= cfg.keepaliveMs) {
                    hp.lastPingMs = nowMs;
                    send_ping(1, nowMs);
                }
                // Host mudo com a sessão aberta: o roteador pode ter trocado a nossa porta (NAT renovado) e o Host
                // descarta pacotes de um endereço que não conhece. Um HELLO (mesmo nonce, contador novo) faz o Host
                // atualizar o nosso endereço sem perder o slot; se for só a internet oscilando, não custa nada.
                if (nowMs - hp.lastRxMs > kRehelloSilenceMs && nowMs - lastPunchMs >= kPunchIntervalMs * 2) {
                    lastPunchMs = nowMs;
                    send_hello(hp.ep, myClientNonce, static_cast<uint16_t>(guestInvite.accountOffset));
                }
            }
            // Evita crescer sem limite com portas de origem efêmeras dos jogos locais
            if (guestClientAddrBySrcPort.size() > 4096) {
                guestClientAddrBySrcPort.clear();
                guestProxyIdxBySrcPort.clear();
            }
        }
    }

    // Quanto o select pode dormir: longo quando não há nada a fazer, curto só quando há prazo próximo
    uint64_t compute_wait_ms(uint64_t nowMs) const {
        uint64_t wait = peers.empty() ? kIdleWaitNoPeersMs : kIdleWaitPeersMs;
        auto until = [&](uint64_t due) {
            const uint64_t left = (due > nowMs) ? (due - nowMs) : 0;
            wait = std::min(wait, left);
        };
        const bool punching = (mode == DirectTunnelMode::Guest)
                                  ? (peers.find(1) == peers.end())
                                  : (!punchTargets.empty() && nowMs < punchUntilMs);
        if (punching) until(lastPunchMs + kPunchIntervalMs);
        for (const auto& [slot, p] : peers) {
            if (p.connected) until(p.lastPingMs + cfg.keepaliveMs);
        }
        for (const auto& [k, st] : tcpStreams) {
            for (const auto& [seq, pc] : st.inFlight) until(pc.nextDueMs);
            if (st.isOpener && !st.remoteReady) until(st.openSentMs + rto_for(st.peerSlot, st.openRetries));
            // O fechamento só é reenviado depois que os dados em voo forem confirmados (mesma regra do retransmit_streams);
            // incluir o prazo antes disso deixava o select com 1 ms e o laço girando
            if (st.closeSent && !st.closeAcked && st.inFlight.empty()) {
                until(st.closeSentMs + rto_for(st.peerSlot, st.closeRetries));
            }
        }
        return std::max<uint64_t>(wait, 1);
    }

    void read_outer(SOCKET s, bool isV6, uint64_t tickMs) {
        uint8_t* rxBuf = rxScratch.data();
        for (int iter = 0; iter < 32; ++iter) {
            EndpointAddr from{};
            from.isIpv6 = isV6;
            int flen = isV6 ? static_cast<int>(sizeof(from.v6)) : static_cast<int>(sizeof(from.v4));
            sockaddr* fp = isV6 ? reinterpret_cast<sockaddr*>(&from.v6) : reinterpret_cast<sockaddr*>(&from.v4);
            const int n = recvfrom(s, reinterpret_cast<char*>(rxBuf), static_cast<int>(rxScratch.size()), 0, fp, &flen);
            if (n <= 0) break;
            handle_outer_packet(from, rxBuf, n, tickMs);
        }
    }

    void forward_local_udp(SOCKET s, uint8_t slot, uint16_t dstPort, uint8_t flags, bool rememberClient,
                           size_t proxyIdx) {
        uint8_t* rxBuf = rxScratch.data();
        sockaddr_in from{};
        int flen = sizeof(from);
        const int n = recvfrom(s, reinterpret_cast<char*>(rxBuf), static_cast<int>(kMaxUdpPayload), 0,
                               reinterpret_cast<sockaddr*>(&from), &flen);
        if (n <= 0) return;
        const uint16_t srcPort = ntohs(from.sin_port);
        if (rememberClient) {
            guestClientAddrBySrcPort[srcPort] = from;
            guestProxyIdxBySrcPort[srcPort]   = proxyIdx;
        }
        std::vector<uint8_t> pkt(5 + static_cast<size_t>(n));
        wr16(pkt.data(), srcPort);
        wr16(pkt.data() + 2, dstPort);
        pkt[4] = flags;
        std::memcpy(pkt.data() + 5, rxBuf, static_cast<size_t>(n));
        send_to_peer(slot, direct_msg::UdpPacket, pkt.data(), pkt.size());
    }

    void accept_forwarders(fd_set& rfds, uint64_t tickMs) {
        for (auto& tf : tcpForwarders) {
            if (!FD_ISSET(tf.listenSock, &rfds)) continue;
            SOCKET cli = accept(tf.listenSock, nullptr, nullptr);
            if (cli == INVALID_SOCKET) continue;
            auto pit = peers.find(tf.targetSlot);
            if (pit == peers.end() || !pit->second.connected) {
                closesocket(cli);  // Ninguém do outro lado ainda: recusa na hora em vez de pendurar
                continue;
            }
            net::set_nonblocking(cli);
            net::set_tcp_nodelay(cli);

            uint32_t sid = 0;
            for (int guard = 0; guard < 4; ++guard) {
                const uint32_t seq = (nextStreamSeq++) & 0x7FFFFFFFu;
                if (seq == 0) continue;
                sid = (mode == DirectTunnelMode::Host) ? (0x80000000u | seq) : seq;
                if (tcpStreams.count(stream_key(tf.targetSlot, sid)) == 0) break;
                sid = 0;
            }
            if (sid == 0) {
                closesocket(cli);
                continue;
            }
            TcpStream st{};
            st.streamId       = sid;
            st.peerSlot       = tf.targetSlot;
            st.sock           = cli;
            st.remoteReady    = false;
            st.isOpener       = true;
            st.targetPort     = tf.remotePort;
            st.createdMs      = tickMs;
            st.openSentMs     = tickMs;
            st.lastProgressMs = tickMs;
            st.lastActivityMs = tickMs;
            send_tcp_open(st);
            tcpStreams.emplace(stream_key(tf.targetSlot, sid), std::move(st));
            std::lock_guard<std::mutex> lk(statusMu);
            ++status.tcpStreamsOpened;
        }
    }

    // Passa para o buffer local os blocos já em ordem, até o teto; o resto espera no reorderBuf.
    void drain_reorder(TcpStream& st) {
        while (st.localTxBuf.size() < kTcpMaxLocalTxBuf) {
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
    }

    // I/O dos streams TCP ativos (comum a Host e Guest)
    void pump_streams(fd_set& rfds, fd_set& wfds, fd_set& efds, uint64_t tickMs) {
        for (auto it = tcpStreams.begin(); it != tcpStreams.end(); ) {
            auto& st = it->second;
            bool drop = false;
            // No Windows, um connect() não bloqueante que falha só aparece no conjunto de exceções.
            if (st.sock != INVALID_SOCKET && st.localConnecting &&
                (FD_ISSET(st.sock, &wfds) || FD_ISSET(st.sock, &efds))) {
                int err = 0;
                int errLen = sizeof(err);
                getsockopt(st.sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &errLen);
                if (err == 0 && FD_ISSET(st.sock, &efds)) err = WSAECONNREFUSED;
                st.localConnecting = false;
                send_open_ack(st.peerSlot, st.streamId, err == 0);
                if (err != 0) drop = true;
            }
            if (!drop && st.sock != INVALID_SOCKET && !st.localConnecting) {
                if (!st.localTxBuf.empty() && FD_ISSET(st.sock, &wfds)) {
                    const int wn = send(st.sock, reinterpret_cast<const char*>(st.localTxBuf.data()),
                                        static_cast<int>(st.localTxBuf.size()), 0);
                    if (wn > 0) {
                        const bool wasFull = st.localTxBuf.size() >= kTcpMaxLocalTxBuf;
                        st.localTxBuf.erase(st.localTxBuf.begin(), st.localTxBuf.begin() + wn);
                        st.lastActivityMs = tickMs;
                        if (wasFull && !st.reorderBuf.empty()) {
                            const uint32_t before = st.nextRecvSeq;
                            drain_reorder(st);
                            if (st.nextRecvSeq != before) send_tcp_ack(st.peerSlot, st.streamId, st.nextRecvSeq);
                        }
                    } else if (wn < 0 && WSAGetLastError() != WSAEWOULDBLOCK) {
                        drop = true;
                    }
                }
                if (!drop && !st.localReadEof && st.remoteReady &&
                    (st.nextSendSeq - st.ackedSeq) < kTcpMaxWindow && FD_ISSET(st.sock, &rfds)) {
                    uint8_t chunk[kTcpChunkSize];
                    const int rn = recv(st.sock, reinterpret_cast<char*>(chunk), sizeof(chunk), 0);
                    if (rn > 0) {
                        const uint32_t seq = st.nextSendSeq++;
                        // Começo de uma rajada nova: o relógio de "sem progresso" conta a partir daqui, não do último
                        // ACK de minutos atrás (senão uma conexão parada morria no primeiro byte que mandava)
                        if (st.inFlight.empty()) st.lastProgressMs = tickMs;
                        PendingChunk pc;
                        pc.data.assign(chunk, chunk + rn);
                        pc.lastSentMs = tickMs;
                        pc.nextDueMs  = tickMs + rto_for(st.peerSlot, 0);
                        send_tcp_chunk(st, seq, pc.data);
                        st.inFlight[seq] = std::move(pc);
                        st.lastActivityMs = tickMs;
                        std::lock_guard<std::mutex> lk(statusMu);
                        status.tcpBytesRelayed += static_cast<uint64_t>(rn);
                    } else if (rn == 0 || (rn < 0 && WSAGetLastError() != WSAEWOULDBLOCK)) {
                        st.localReadEof = true;
                        if (!st.closeSent) {
                            st.closeSent   = true;
                            st.closeSentMs = tickMs;
                            send_tcp_close(st.peerSlot, st.streamId, st.nextSendSeq);
                        }
                    }
                }
            }
            bool clean = false;
            if (!drop && st.remoteClosed && st.nextRecvSeq >= st.remoteFinalSeq && st.localTxBuf.empty()) {
                if (st.sock != INVALID_SOCKET && !st.localShutdown) {
                    shutdown(st.sock, SD_SEND);
                    st.localShutdown = true;
                }
                // Só some quando o outro lado confirmou o nosso fechamento (senão ele ficaria esperando para sempre)
                if (st.localReadEof && st.inFlight.empty() && st.closeAcked) {
                    drop  = true;
                    clean = true;
                }
            }
            if (drop) {
                // Erro no socket local: avisa o outro lado para fechar também (TcpOpenAck ok=0 = reset)
                if (!clean) send_open_ack(st.peerSlot, st.streamId, false);
                close_stream(st);
                it = tcpStreams.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Reenvia o que se perdeu (abertura, blocos de dados e fechamento) no tempo do ping medido e descarta streams
    // sem nenhum progresso por cfg.tcpStallMs (antes eram 3 s fixos: um soluço do Wi-Fi derrubava a conexão do jogo)
    void retransmit_streams(uint64_t tickMs) {
        for (auto it = tcpStreams.begin(); it != tcpStreams.end(); ) {
            auto& st = it->second;
            bool dead = false;
            bool notify = true;
            if (st.localConnecting && tickMs - st.createdMs > kTcpConnectTimeoutMs) {
                dead = true;
            }
            if (!dead && st.isOpener && !st.remoteReady) {
                if (tickMs - st.createdMs > kTcpConnectTimeoutMs + cfg.tcpStallMs / 2) {
                    dead = true;
                } else if (tickMs - st.openSentMs >= rto_for(st.peerSlot, st.openRetries)) {
                    st.openSentMs = tickMs;
                    ++st.openRetries;
                    send_tcp_open(st);
                }
            }
            if (!dead) {
                for (auto& [seq, pc] : st.inFlight) {
                    if (tickMs >= pc.nextDueMs) {
                        pc.lastSentMs = tickMs;
                        ++pc.retries;
                        pc.nextDueMs = tickMs + rto_for(st.peerSlot, pc.retries);
                        send_tcp_chunk(st, seq, pc.data);
                    }
                }
                if (!st.inFlight.empty() && tickMs - st.lastProgressMs > cfg.tcpStallMs) dead = true;
            }
            if (!dead && st.closeSent && !st.closeAcked && st.inFlight.empty()) {
                if (st.closeRetries >= 12) {
                    st.closeAcked = true;  // outro lado antigo (sem TcpCloseAck) ou já foi embora
                } else if (tickMs - st.closeSentMs >= rto_for(st.peerSlot, st.closeRetries)) {
                    st.closeSentMs = tickMs;
                    ++st.closeRetries;
                    send_tcp_close(st.peerSlot, st.streamId, st.nextSendSeq);
                }
            }
            if (!dead && st.remoteClosed && st.nextRecvSeq >= st.remoteFinalSeq && st.localTxBuf.empty() &&
                tickMs - st.lastActivityMs > cfg.tcpStallMs) {
                dead   = true;  // fechou dos dois lados e ficou parado: limpeza
                notify = false;
            }
            if (dead) {
                if (notify) send_open_ack(st.peerSlot, st.streamId, false);
                close_stream(st);
                it = tcpStreams.erase(it);
            } else {
                ++it;
            }
        }
        // Esquece os fechados há mais de 2 min
        for (auto it = recentlyClosed.begin(); it != recentlyClosed.end(); ) {
            if (tickMs - it->second > 120000) {
                it = recentlyClosed.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Uma exceção sem catch na thread do túnel chamaria std::terminate e fecharia o SplitForge inteiro.
    void run_loop(const std::atomic<bool>& stopFlag) {
        while (!stopFlag.load()) {
            try {
                run_loop_body(stopFlag);
                return;
            } catch (const std::exception& e) {
                Logger::instance().error("DirectNet", std::string("Erro inesperado na thread do túnel: ") + e.what());
            } catch (...) {
                Logger::instance().error("DirectNet", "Erro inesperado na thread do túnel");
            }
            Sleep(50);
        }
    }

    void run_loop_body(const std::atomic<bool>& stopFlag) {
        while (!stopFlag.load()) {
            const uint64_t nowMs = GetTickCount64();
            drain_commands(nowMs);
            periodic(nowMs);

            fd_set rfds, wfds, efds;
            FD_ZERO(&rfds);
            FD_ZERO(&wfds);
            FD_ZERO(&efds);
            if (udp6     != INVALID_SOCKET) FD_SET(udp6,     &rfds);
            if (udp4     != INVALID_SOCKET) FD_SET(udp4,     &rfds);
            if (ctrlSock != INVALID_SOCKET) FD_SET(ctrlSock, &rfds);
            for (auto& [slot, p] : peers) {
                for (auto& kv : p.hostIngressUdp) FD_SET(kv.first, &rfds);
            }
            for (auto& [k, rs] : hostUdpReplies) FD_SET(rs.sock, &rfds);
            for (auto& up : guestUdpProxies) FD_SET(up.sock, &rfds);
            for (auto& tf : tcpForwarders) FD_SET(tf.listenSock, &rfds);
            for (auto& [sid, st] : tcpStreams) {
                if (st.sock == INVALID_SOCKET) continue;
                if (st.localConnecting) {
                    FD_SET(st.sock, &wfds);
                    FD_SET(st.sock, &efds);
                } else {
                    if (!st.localReadEof && st.remoteReady && (st.nextSendSeq - st.ackedSeq) < kTcpMaxWindow) {
                        FD_SET(st.sock, &rfds);
                    }
                    if (!st.localTxBuf.empty()) FD_SET(st.sock, &wfds);
                }
            }

            const uint64_t waitMs = compute_wait_ms(nowMs);
            timeval tv{};
            tv.tv_sec  = static_cast<long>(waitMs / 1000);
            tv.tv_usec = static_cast<long>((waitMs % 1000) * 1000);
            const int ready = select(0, &rfds, &wfds, &efds, &tv);
            const uint64_t tickMs = GetTickCount64();

            if (ready > 0) {
                if (udp6 != INVALID_SOCKET && FD_ISSET(udp6, &rfds)) read_outer(udp6, true, tickMs);
                if (udp4 != INVALID_SOCKET && FD_ISSET(udp4, &rfds)) read_outer(udp4, false, tickMs);
                if (ctrlSock != INVALID_SOCKET && FD_ISSET(ctrlSock, &rfds)) handle_ctrl_rpc();

                if (mode == DirectTunnelMode::Host) {
                    // Entrada UDP local do Host (jogos do Host -> IP virtual do Convidado 127.10.0.<slot>)
                    for (auto& [slot, p] : peers) {
                        for (auto& kv : p.hostIngressUdp) {
                            if (!FD_ISSET(kv.first, &rfds)) continue;
                            const uint8_t flags = (kv.second == cfg.steamPort) ? 0x03u : 0x01u;
                            forward_local_udp(kv.first, slot, kv.second, flags, false, 0);
                        }
                    }
                    // Respostas UDP locais do Host (jogos do Host respondendo para 127.10.0.<slot>:efêmera -> Guest)
                    for (auto& [k, rs] : hostUdpReplies) {
                        if (!FD_ISSET(rs.sock, &rfds)) continue;
                        rs.lastUsedMs = tickMs;
                        forward_local_udp(rs.sock, rs.peerSlot, rs.guestSrcPort, 0x00u, false, 0);
                    }
                } else {
                    // Sockets UDP de proxy local do Guest -> criptografa e encaminha ao Host
                    for (size_t idx = 0; idx < guestUdpProxies.size(); ++idx) {
                        auto& up = guestUdpProxies[idx];
                        if (!FD_ISSET(up.sock, &rfds)) continue;
                        forward_local_udp(up.sock, 1, up.remoteDstPort, up.flags, true, idx);
                    }
                }

                accept_forwarders(rfds, tickMs);
                pump_streams(rfds, wfds, efds, tickMs);
            }

            retransmit_streams(tickMs);
            sync_status_snapshot();
        }
    }

    void sync_status_snapshot() {
        std::lock_guard<std::mutex> lk(statusMu);
        ++status.loopPasses;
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

    // Inicializa a criptografia da sessão (uma vez) e o contador de envio
    bool init_crypto(const std::string& keyHex) {
        if (!direct_crypto_derive_keys(keyHex, encKey, macKey)) return false;
        if (!cipher.init(encKey, macKey)) return false;
        txCounter = initial_tx_counter();
        return true;
    }

    // Abre os sockets externos dual-stack; devolve false se nenhum dos dois abriu
    bool open_outer_sockets(uint16_t port) {
        const net::DualStackUdp ds = net::bind_dual_stack_udp(port);
        udp6        = ds.udp6;
        udp4        = ds.udp4;
        boundV6Port = ds.port6;
        boundV4Port = ds.port4;
        if (udp6 == INVALID_SOCKET && udp4 == INVALID_SOCKET) {
            Logger::instance().error("DirectNet", "Falha no bind UDP do túnel na porta " + std::to_string(port) +
                                                      " (erro WSA " + std::to_string(ds.wsaErr) + ").");
            return false;
        }
        return true;
    }

    NatProbeResult probe(bool external, bool tryUpnp) {
        NatProbeResult r;
        if (external) {
            r = DirectNat::probe_network(udp6, boundV6Port, udp4, boundV4Port, tryUpnp);
        } else {
            r.localLanIpv4   = "127.0.0.1";
            r.hasPublicIpv6  = (udp6 != INVALID_SOCKET);
            r.publicIpv6     = "::1";
            r.publicIpv6Port = boundV6Port;
            r.hasPublicIpv4  = (udp4 != INVALID_SOCKET);
            r.publicIpv4     = "127.0.0.1";
            r.publicIpv4Port = boundV4Port;
            r.summary        = "Modo de teste DirectNet em loopback";
        }
        // Passa os sockets externos para não bloqueantes DEPOIS que as sondagens STUN terminam
        if (udp6 != INVALID_SOCKET) {
            net::set_nonblocking(udp6);
            net::set_socket_buffers(udp6, kOuterSockBuf);
        }
        if (udp4 != INVALID_SOCKET) {
            net::set_nonblocking(udp4);
            net::set_socket_buffers(udp4, kOuterSockBuf);
        }
        return r;
    }
};

DirectTunnel::DirectTunnel() = default;

DirectTunnel::~DirectTunnel() {
    stop();
}

std::string DirectTunnel::virtual_ip_for_slot(uint8_t slot) {
    return "127.10.0." + std::to_string(static_cast<unsigned>(slot));
}

namespace {
const char* kErrWsa = "Não foi possível iniciar a rede do Windows (WSAStartup falhou). Reinicie o SplitForge e tente de novo.";
}  // namespace

bool DirectTunnel::start_host(const DirectTunnelConfig& cfg, std::string* outErr) {
    stop();
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        if (outErr) *outErr = kErrWsa;
        return false;
    }

    auto* impl = new Impl();
    impl->mode  = DirectTunnelMode::Host;
    impl->myDir = kDirectDirFromHost;
    impl->cfg   = cfg;
    if (impl->cfg.peerTimeoutMs < 1000) impl->cfg.peerTimeoutMs = 1000;
    if (impl->cfg.keepaliveMs == 0 || impl->cfg.keepaliveMs >= impl->cfg.peerTimeoutMs) {
        impl->cfg.keepaliveMs = std::max<uint32_t>(200, impl->cfg.peerTimeoutMs / 4);
    }
    if (impl->cfg.sessionKeyHex.size() != 32) {
        impl->cfg.sessionKeyHex = DirectNat::generate_random_hex_key_128();
    }
    if (!impl->init_crypto(impl->cfg.sessionKeyHex)) {
        delete impl;
        WSACleanup();
        if (outErr) *outErr = "Não foi possível preparar a criptografia da sessão DirectNet (chave inválida ou falha do Windows).";
        return false;
    }

    // 1-2. Sockets externos IPv6 (V6ONLY) + IPv4 na mesma porta
    if (!impl->open_outer_sockets(cfg.tunnelPort)) {
        delete impl;
        WSACleanup();
        if (outErr) {
            *outErr = cfg.tunnelPort != 0
                          ? "Não foi possível abrir a porta UDP " + std::to_string(cfg.tunnelPort) +
                                " do DirectNet. Feche o outro programa que está usando essa porta (ou outra cópia do "
                                "SplitForge) e tente de novo."
                          : "Não foi possível abrir uma porta UDP para o DirectNet neste PC.";
        }
        return false;
    }

    // 3. Sonda NAT/STUN/UPnP usando EXATAMENTE os sockets vinculados para os mapeamentos de porta do NAT baterem com o túnel
    const NatProbeResult probe = impl->probe(cfg.probeExternalNat, cfg.tryUpnpMap);

    // 4. Socket RPC de Controle em localhost (usado pelo HookFlag_LanSocketBridge para roteamento TCP dinâmico por IP virtual)
    impl->ctrlSock = bind_loopback_udp("127.0.0.1", 0, false, &impl->ctrlPort);

    DirectInvite inv{};
    inv.hostIpv6      = probe.hasPublicIpv6 ? probe.publicIpv6 : "";
    inv.hostIpv4      = probe.hasPublicIpv4 ? probe.publicIpv4 : "";
    inv.v6Port        = probe.hasPublicIpv6 ? probe.publicIpv6Port : impl->boundV6Port;
    inv.v4Port        = probe.hasPublicIpv4 ? probe.publicIpv4Port : impl->boundV4Port;
    inv.hostLanIpv4   = probe.localLanIpv4;
    inv.lanPort       = impl->boundV4Port;  // na LAN vale a porta do socket, não a pública do STUN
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

    // 5. Renova o mapeamento UPnP (lease de 1 h) a cada 30 min enquanto o Host estiver ativo
    if (probe.upnp.mapped) {
        auto k = std::make_shared<UpnpKeeper>();
        k->info         = probe.upnp;
        k->lanIp        = probe.localLanIpv4;
        k->internalPort = probe.upnp.mappedPort;
        k->externalPort = probe.upnp.mappedPort;
        impl->upnpKeeper = k;
        impl->upnpThread = std::thread(upnp_keeper_thread, k);
    }

    impl_ = impl;
    ctrlRpcPort_.store(impl->ctrlPort);
    stopFlag_.store(false);
    running_.store(true);

    Logger::instance().info(
        "DirectNet",
        "Servidor DirectNet do Host iniciado (UDP v6=" + std::to_string(impl->boundV6Port) +
            ", v4=" + std::to_string(impl->boundV4Port) +
            ", ctrlRpc=" + std::to_string(impl->ctrlPort) + ", protocolo v" + std::to_string(kProtoVer) + ") — " +
            probe.summary);

    worker_ = std::thread([this]() { impl_->run_loop(stopFlag_); });
    return true;
}

bool DirectTunnel::start_guest(const DirectInvite& invite, const DirectTunnelConfig& localCfg, std::string* outErr) {
    stop();
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        if (outErr) *outErr = kErrWsa;
        return false;
    }

    auto* impl = new Impl();
    impl->mode        = DirectTunnelMode::Guest;
    impl->myDir       = kDirectDirFromGuest;
    impl->cfg         = localCfg;
    impl->guestInvite = invite;
    if (impl->cfg.steamPort == 0) impl->cfg.steamPort = invite.steamPort;
    if (impl->cfg.gamePort == 0)  impl->cfg.gamePort  = invite.gamePort;
    if (impl->cfg.peerTimeoutMs < 1000) impl->cfg.peerTimeoutMs = 1000;
    if (impl->cfg.keepaliveMs == 0 || impl->cfg.keepaliveMs >= impl->cfg.peerTimeoutMs) {
        impl->cfg.keepaliveMs = std::max<uint32_t>(200, impl->cfg.peerTimeoutMs / 4);
    }

    if (!impl->init_crypto(invite.sessionKeyHex)) {
        delete impl;
        WSACleanup();
        if (outErr) *outErr = "O código de convite tem uma chave de sessão inválida. Peça um convite novo ao Host.";
        return false;
    }
    BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&impl->myClientNonce), sizeof(impl->myClientNonce),
                    BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (impl->myClientNonce == 0) impl->myClientNonce = GetCurrentProcessId() ^ static_cast<uint32_t>(GetTickCount64());
    if (impl->myClientNonce == 0) impl->myClientNonce = 1;

    // Sockets UDP externos dual-stack (portas efêmeras no Guest)
    if (!impl->open_outer_sockets(0)) {
        delete impl;
        WSACleanup();
        if (outErr) *outErr = "Não foi possível abrir os sockets UDP do DirectNet neste PC. Verifique o firewall e tente de novo.";
        return false;
    }

    // Sonda os endpoints públicos do próprio Guest para ele já ter um código de retorno de hole punch SFP|... se precisar
    const NatProbeResult probe = impl->probe(localCfg.probeExternalNat, false);

    // Monta a lista de candidatos do Host (disputa IPv6, IPv4 público e IPv4 da LAN ao mesmo tempo!)
    EndpointAddr ep{};
    if (EndpointAddr::make_v6(invite.hostIpv6, invite.v6Port, ep)) impl->punchTargets.push_back(ep);
    if (EndpointAddr::make_v4(invite.hostIpv4, invite.v4Port, ep)) impl->punchTargets.push_back(ep);
    if (invite.v6Port != invite.v4Port && EndpointAddr::make_v4(invite.hostIpv4, invite.v6Port, ep)) {
        impl->punchTargets.push_back(ep);
    }
    if (EndpointAddr::make_v4(invite.hostLanIpv4, direct_invite_lan_port(invite), ep)) {
        impl->punchTargets.push_back(ep);
    }
    if (impl->punchTargets.empty()) {
        impl->cleanup_sockets();
        delete impl;
        WSACleanup();
        if (outErr) *outErr = "O convite não traz nenhum endereço do Host que dê para alcançar. Peça um convite novo ao Host.";
        return false;
    }

    // Proxies locais do Host virtual do Guest em 127.10.0.1
    impl->ctrlSock     = bind_loopback_udp("127.0.0.1", 0, false, &impl->ctrlPort);
    impl->guestSteamTx = bind_loopback_udp("127.10.0.1", 0, true);

    impl->ensure_guest_udp_proxy("127.10.0.1", impl->cfg.steamPort, invite.steamPort, 0x03u);
    impl->ensure_guest_udp_proxy("127.10.0.1", impl->cfg.photonNamePort, invite.photonPort, 0x00u);
    impl->ensure_guest_udp_proxy("127.10.0.1", impl->cfg.photonMasterPort, impl->cfg.photonMasterPort, 0x00u);
    impl->ensure_guest_udp_proxy("127.10.0.1", impl->cfg.photonGamePort, impl->cfg.photonGamePort, 0x00u);

    // Encaminhadores TCP do Photon em 127.10.0.1 para os clientes TCP Photon do Guest conectarem sem atrito
    impl->ensure_tcp_forwarder("127.10.0.1", impl->cfg.photonTcpNamePort,   1, impl->cfg.photonTcpNamePort, true);
    impl->ensure_tcp_forwarder("127.10.0.1", impl->cfg.photonTcpMasterPort, 1, impl->cfg.photonTcpMasterPort, true);
    impl->ensure_tcp_forwarder("127.10.0.1", impl->cfg.photonTcpGamePort,   1, impl->cfg.photonTcpGamePort, true);

    if (impl->cfg.gamePort != 0) {
        for (uint16_t off = 0; off < 3; ++off) {
            const uint16_t gp = static_cast<uint16_t>(impl->cfg.gamePort + off);
            impl->ensure_guest_udp_proxy("127.10.0.1", gp, gp, 0x00u);
            if (impl->cfg.bindLocalhostGameProxy) {
                impl->ensure_guest_udp_proxy("127.0.0.1", gp, gp, 0x00u);
            }
        }
        impl->ensure_tcp_forwarder("127.10.0.1", impl->cfg.gamePort, 1, impl->cfg.gamePort, true);
        if (impl->cfg.bindLocalhostGameProxy) {
            impl->ensure_tcp_forwarder("127.0.0.1", impl->cfg.gamePort, 1, impl->cfg.gamePort, true);
        }
    }

    PunchReturnCode pr{};
    pr.guestIpv6    = probe.hasPublicIpv6 ? probe.publicIpv6 : "";
    pr.guestIpv4    = probe.hasPublicIpv4 ? probe.publicIpv4 : "";
    pr.v6Port       = probe.hasPublicIpv6 ? probe.publicIpv6Port : impl->boundV6Port;
    pr.v4Port       = probe.hasPublicIpv4 ? probe.publicIpv4Port : impl->boundV4Port;
    pr.guestLanIpv4 = probe.localLanIpv4;
    pr.lanPort      = impl->boundV4Port;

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

    worker_ = std::thread([this]() { impl_->run_loop(stopFlag_); });
    return true;
}

bool DirectTunnel::add_guest_punch_return(const PunchReturnCode& pr) {
    std::lock_guard<std::mutex> life(implMu_);
    if (!running_.load() || !impl_) return false;
    std::vector<EndpointAddr> eps;
    EndpointAddr ep{};
    if (EndpointAddr::make_v6(pr.guestIpv6, pr.v6Port, ep)) eps.push_back(ep);
    if (EndpointAddr::make_v4(pr.guestIpv4, pr.v4Port, ep)) eps.push_back(ep);
    if (EndpointAddr::make_v4(pr.guestLanIpv4, punch_return_lan_port(pr), ep)) eps.push_back(ep);
    if (eps.empty()) return false;

    std::lock_guard<std::mutex> lk(impl_->cmdMu);
    for (const auto& e : eps) impl_->pendingPunchAdds.push_back(e);
    Logger::instance().info("DirectNet", "Alvo de Hole-Punch do Guest adicionado (" + std::to_string(eps.size()) +
                                             " endereço(s)).");
    return true;
}

void DirectTunnel::add_dynamic_game_port(uint16_t port) {
    std::lock_guard<std::mutex> life(implMu_);
    if (!running_.load() || !impl_ || port == 0) return;
    std::lock_guard<std::mutex> lk(impl_->cmdMu);
    impl_->dynamicPorts.insert(port);
    impl_->pendingGamePorts.push_back(port);
}

void DirectTunnel::stop() {
    if (!running_.exchange(false)) return;
    stopFlag_.store(true);
    if (worker_.joinable()) worker_.join();  // O laço dorme no máximo 500 ms
    ctrlRpcPort_.store(0);
    if (impl_) {
        // A remoção do mapeamento UPnP roda na thread de renovação; espera no máximo kStopWaitUpnpMs e depois a solta
        if (impl_->upnpKeeper) {
            auto k = impl_->upnpKeeper;
            bool done = false;
            {
                std::unique_lock<std::mutex> lk(k->mu);
                k->stopReq = true;
                k->cv.notify_all();
                done = k->cv.wait_for(lk, std::chrono::milliseconds(kStopWaitUpnpMs), [&] { return k->done; });
            }
            if (impl_->upnpThread.joinable()) {
                if (done) impl_->upnpThread.join();
                else impl_->upnpThread.detach();
            }
        }
        impl_->cleanup_sockets();
        std::lock_guard<std::mutex> life(implMu_);
        delete impl_;
        impl_ = nullptr;
    }
    WSACleanup();
}

DirectTunnelStatus DirectTunnel::get_status() const {
    std::lock_guard<std::mutex> life(implMu_);
    if (!running_.load() || !impl_) return DirectTunnelStatus{};
    std::lock_guard<std::mutex> lk(impl_->statusMu);
    return impl_->status;
}

std::vector<std::string> DirectTunnel::active_virtual_peer_ips() const {
    std::vector<std::string> ips;
    std::lock_guard<std::mutex> life(implMu_);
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
