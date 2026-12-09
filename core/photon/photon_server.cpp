// O fd_set padrão do MinGW só cabe 64 sockets; com peers TCP o servidor pode passar disso.
#ifndef FD_SETSIZE
#define FD_SETSIZE 512
#endif

#include "core/photon/photon_server.hpp"

#include "core/diagnostics/logger.hpp"
#include "core/network/lan_network.hpp"
#include "core/network/net_util.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <unordered_map>
#include <vector>

namespace sf::photon {

namespace {

// Tipos de comando ENet do Photon conferidos (do NCommand do Photon3Unity3D.dll)
constexpr uint8_t kCmdAck                      = 1;
// Teto do cache de eventos de uma sala (cada jogador novo recebe tudo de novo ao entrar)
constexpr size_t  kMaxCachedEventsPerRoom      = 10000;
constexpr size_t  kMaxCachedBytesPerRoom       = 32u * 1024 * 1024;  // além da quantidade, um teto de memória
constexpr uint64_t kReliableGiveUpMs           = 10000;  // Comando confiável sem ACK por mais que isso desliga o par
constexpr uint8_t kCmdConnect                  = 2;
constexpr uint8_t kCmdVerifyConnect            = 3;
constexpr uint8_t kCmdDisconnect               = 4;
constexpr uint8_t kCmdPing                     = 5;
constexpr uint8_t kCmdSendReliable             = 6;
constexpr uint8_t kCmdSendUnreliable           = 7;
constexpr uint8_t kCmdSendFragment             = 8;
constexpr uint8_t kCmdSendUnsequenced          = 11;
constexpr uint8_t kCmdSendReliableUnsequenced  = 14;
constexpr uint8_t kCmdSendFragmentUnsequenced  = 15;
constexpr uint8_t kCmdAckUnsequenced           = 16;

constexpr uint8_t kFlagUnreliable              = 0;
constexpr uint8_t kFlagReliable                = 1;
constexpr uint8_t kFlagUnreliableUnseq         = 2;
constexpr uint8_t kFlagReliableUnseq           = 3;
constexpr uint8_t kControlChannel              = 255;

// EgMessageType do Photon conferido (do Photon3Unity3D.dll)
constexpr uint8_t kMsgInit                     = 0;
constexpr uint8_t kMsgInitResponse             = 1;
constexpr uint8_t kMsgOperation                = 2;
constexpr uint8_t kMsgOperationResponse        = 3;
constexpr uint8_t kMsgEvent                    = 4;
constexpr uint8_t kMsgInternalOpRequest        = 6;
constexpr uint8_t kMsgInternalOpResponse       = 7;

// OperationCode do LoadBalancing do Photon conferido (do PhotonRealtime.dll)
constexpr uint8_t kOpGetGameList               = 217;
constexpr uint8_t kOpServerSettings            = 218;
constexpr uint8_t kOpWebRpc                    = 219;
constexpr uint8_t kOpGetRegions                = 220;
constexpr uint8_t kOpGetLobbyStats             = 221;
constexpr uint8_t kOpFindFriends               = 222;
constexpr uint8_t kOpJoinRandomGame            = 225;
constexpr uint8_t kOpJoinGame                  = 226;
constexpr uint8_t kOpCreateGame                = 227;
constexpr uint8_t kOpLeaveLobby                = 228;
constexpr uint8_t kOpJoinLobby                 = 229;
constexpr uint8_t kOpAuthenticate              = 230;
constexpr uint8_t kOpAuthenticateOnce          = 231;
constexpr uint8_t kOpChangeGroups              = 248;
constexpr uint8_t kOpGetProperties             = 251;
constexpr uint8_t kOpSetProperties             = 252;
constexpr uint8_t kOpRaiseEvent                = 253;
constexpr uint8_t kOpLeave                     = 254;

// ParameterCode do Photon conferido (do PhotonRealtime.dll)
constexpr uint8_t kParamRoomName               = 255;
constexpr uint8_t kParamActorNr                = 254;
constexpr uint8_t kParamTargetActorNr          = 253;
constexpr uint8_t kParamActorList              = 252;
constexpr uint8_t kParamProperties             = 251;
constexpr uint8_t kParamBroadcast              = 250;
constexpr uint8_t kParamPlayerProperties       = 249;
constexpr uint8_t kParamGameProperties         = 248;
constexpr uint8_t kParamCache                  = 247;
constexpr uint8_t kParamReceiverGroup          = 246;
constexpr uint8_t kParamData                   = 245;
constexpr uint8_t kParamCode                   = 244;
constexpr uint8_t kParamCleanupCacheOnLeave    = 241;
constexpr uint8_t kParamGroup                  = 240;
constexpr uint8_t kParamRemove                 = 239;
constexpr uint8_t kParamAdd                    = 238;
constexpr uint8_t kParamEmptyRoomTtl           = 236;
constexpr uint8_t kParamPlayerTtl              = 235;
constexpr uint8_t kParamIsInactive             = 233;
constexpr uint8_t kParamAddress                = 230;
constexpr uint8_t kParamPeerCount              = 229;
constexpr uint8_t kParamGameCount              = 228;
constexpr uint8_t kParamMasterPeerCount        = 227;
constexpr uint8_t kParamUserId                 = 225;
constexpr uint8_t kParamAppId                  = 224;
constexpr uint8_t kParamPosition               = 223;
constexpr uint8_t kParamGameList               = 222;
constexpr uint8_t kParamToken                  = 221;
constexpr uint8_t kParamAppVersion             = 220;
constexpr uint8_t kParamJoinMode               = 215;
constexpr uint8_t kParamLobbyName              = 213;
constexpr uint8_t kParamLobbyType              = 212;
constexpr uint8_t kParamRegion                 = 210;
constexpr uint8_t kParamMasterClientId         = 203;
constexpr uint8_t kParamNickName               = 202;

// EventCode do Photon conferido (do PhotonRealtime.dll)
constexpr uint8_t kEvJoin                      = 255;
constexpr uint8_t kEvLeave                     = 254;
constexpr uint8_t kEvPropertiesChanged         = 253;
constexpr uint8_t kEvGameList                  = 230;
constexpr uint8_t kEvGameListUpdate            = 229;
constexpr uint8_t kEvAppStats                  = 226;

// GamePropertyKey e ActorProperties conferidos
constexpr uint8_t kGamePropMaxPlayers          = 255;
constexpr uint8_t kGamePropIsVisible           = 254;
constexpr uint8_t kGamePropIsOpen              = 253;
constexpr uint8_t kGamePropPlayerCount         = 252;
constexpr uint8_t kGamePropRemoved             = 251;
constexpr uint8_t kGamePropCleanupCacheOnLeave = 249;
constexpr uint8_t kGamePropMasterClientId      = 248;
constexpr uint8_t kGamePropPlayerTtl           = 246;
constexpr uint8_t kGamePropEmptyRoomTtl        = 245;
constexpr uint8_t kGamePropMaxPlayersInt       = 243;

constexpr uint8_t kActorPropPlayerName         = 255;
constexpr uint8_t kActorPropIsInactive         = 254;
constexpr uint8_t kActorPropUserId             = 253;

// ErrorCode conferido
constexpr int16_t kErrOk                       = 0;
constexpr int16_t kErrGameAlreadyExists        = 32766;
constexpr int16_t kErrGameFull                 = 32765;
constexpr int16_t kErrGameClosed               = 32764;
constexpr int16_t kErrNoRandomMatch            = 32760;
constexpr int16_t kErrGameDoesNotExist         = 32758;

enum class ServerRole : uint8_t {
    NameServer   = 0,
    MasterServer = 1,
    GameServer   = 2,
};

inline uint16_t rd_be16(const uint8_t* p) { return net::rd16(p); }
inline uint32_t rd_be32(const uint8_t* p) { return net::rd32(p); }
inline void wr_be16(uint8_t* p, uint16_t v) { net::wr16(p, v); }
inline void wr_be32(uint8_t* p, uint32_t v) { net::wr32(p, v); }

uint32_t photon_crc32(const uint8_t* buf, size_t len) {
    static uint32_t table[256]{};
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            table[i] = c;
        }
        init = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc = table[(crc ^ buf[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

uint64_t endpoint_key(const sockaddr_in& addr) {
    return (static_cast<uint64_t>(addr.sin_addr.s_addr) << 16) | static_cast<uint64_t>(ntohs(addr.sin_port));
}

uint32_t now_ms32() {
    return static_cast<uint32_t>(GetTickCount64() & 0xFFFFFFFFULL);
}

std::string make_guid_like(uint64_t seq) {
    uint8_t rnd[8]{};
    random_bytes(rnd, sizeof(rnd));
    char buf[48]{};
    std::snprintf(buf, sizeof(buf), "sf-%08llx-%02x%02x-%02x%02x-%02x%02x%02x%02x",
                  static_cast<unsigned long long>(seq),
                  rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5], rnd[6], rnd[7]);
    return buf;
}

struct FragmentAssembly {
    uint32_t             totalLength = 0;
    uint32_t             fragCount   = 0;
    uint32_t             received    = 0;
    std::vector<bool>    gotPart;
    std::vector<uint8_t> buffer;
    uint64_t             createdTick = 0;
};

struct PendingReliable {
    uint8_t              channel      = 0;
    uint32_t             reliableSeq  = 0;
    std::vector<uint8_t> commandBytes;
    uint64_t             lastSentTick = 0;
    int                  retries      = 0;
    uint64_t             firstSentTick = 0;  // 0 = usa lastSentTick do primeiro envio
};

struct PeerState {
    ServerRole       role          = ServerRole::NameServer;
    SOCKET           sock          = INVALID_SOCKET;
    bool             isTcp         = false;
    sockaddr_in      remoteAddr{};
    uint64_t         epKey         = 0;
    uint16_t         peerId        = 0;
    uint32_t         challenge     = 0;
    bool             useCrc        = false;
    ProtocolVersion  protoVer      = ProtocolVersion::V18;
    bool             connected     = false;
    bool             initialized   = false;
    uint64_t         lastRecvTick  = 0;

    std::vector<uint8_t> tcpRxBuf;
    std::vector<uint8_t> tcpTxBuf;
    bool                 tcpBatching = false;
    bool                 tcpOverflow = false;  // Fila de envio passou do limite: a conexão é derrubada

    std::string      appId;
    std::string      appVersion;
    std::string      userId;
    std::string      nickName;
    std::string      token;
    std::string      lobbyName;
    uint8_t          lobbyType     = 0;
    bool             inLobby       = false;
    std::string      roomKey;      // bucket composto + roomName no GameServer
    int32_t          actorNr       = 0;
    std::set<uint8_t> subscribedGroups;

    PhotonCryptoSession crypto;

    // Controle de sequência ENet por canal
    std::map<uint8_t, uint32_t>            outReliableSeq;
    std::map<uint8_t, uint32_t>            outUnreliableSeq;
    std::map<uint8_t, std::set<uint32_t>>  seenReliableSeq;  // descarta comandos confiáveis recebidos em duplicidade
    // Entrega em ordem por canal (como o ENet): o próximo número esperado (0 = canal ainda sem comando) e os comandos
    // que chegaram antes do anterior, guardados até o buraco ser preenchido pelo reenvio
    struct HeldReliable {
        uint8_t              type = 0;
        std::vector<uint8_t> bytes;
    };
    std::map<uint8_t, uint32_t>                             nextInOrderSeq;
    std::map<uint8_t, std::map<uint32_t, HeldReliable>>    heldReliable;
    std::map<uint8_t, uint64_t>                             heldSinceTick;
    size_t                                                  heldBytes = 0;
    std::deque<PendingReliable>            resendQueue;
    std::map<uint64_t, FragmentAssembly>   fragments;        // chave = (channel<<32)|startSeq
    uint64_t*                              fragBudget = nullptr;  // Contador global de bytes de remontagem do servidor

    PeerState() = default;
    PeerState(const PeerState&) = delete;
    PeerState& operator=(const PeerState&) = delete;
    // Devolve ao teto global a memória das remontagens que ficaram pela metade
    ~PeerState() {
        if (!fragBudget) return;
        for (const auto& [k, fa] : fragments) release_fragment(fa);
    }
    void release_fragment(const FragmentAssembly& fa) {
        if (!fragBudget) return;
        const uint64_t n = fa.totalLength;
        *fragBudget = (*fragBudget >= n) ? (*fragBudget - n) : 0;
    }
};

struct TokenRecord {
    std::string appId;
    std::string appVersion;
    std::string userId;
    std::string nickName;
    uint64_t    createdTick = 0;
};

struct CachedEvent {
    int32_t  senderActorNr = 0;
    uint8_t  eventCode     = 0;
    uint8_t  group         = 0;
    bool     isGlobal      = false;
    PhotonValue data;
    size_t   bytes         = 0;  // tamanho serializado aproximado
};

struct RoomActor {
    int32_t     actorNr = 0;
    uint64_t    peerEpKey = 0;  // 0 se inativo/desconectado
    std::string userId;
    PhotonValue props = PhotonValue::make_hashtable();
    bool        inactive = false;
    uint64_t    inactiveSinceTick = 0;  // quando ficou inativo (o PlayerTTL conta daqui)
};

struct PhotonRoom {
    std::string key;       // bucket + "|" + name
    std::string bucket;    // appId + "|" + appVersion
    std::string name;
    std::string lobbyName;
    uint8_t     lobbyType = 0;

    int32_t     nextActorNr    = 1;
    int32_t     masterClientId = 0;
    int32_t     maxPlayers     = 0;  // 0 = ilimitado
    bool        isOpen         = true;
    bool        isVisible      = true;
    bool        cleanupCacheOnLeave = true;
    int32_t     playerTtl      = 0;
    int32_t     emptyRoomTtl   = 0;
    bool        publishUserId  = true;

    PhotonValue gameProps = PhotonValue::make_hashtable();
    std::map<int32_t, RoomActor> actors;
    std::vector<CachedEvent>     eventCache;
    size_t                       eventCacheBytes = 0;
    bool                         cacheFullWarned = false;  // soma de CachedEvent::bytes (limite em kMaxCachedBytesPerRoom)
    void recount_cache_bytes() {
        eventCacheBytes = 0;
        for (const auto& ce : eventCache) eventCacheBytes += ce.bytes;
    }
    uint64_t    lastActivityTick = 0;

    std::vector<int32_t> active_actor_list() const {
        std::vector<int32_t> list;
        for (const auto& [nr, a] : actors) {
            if (!a.inactive) list.push_back(nr);
        }
        return list;
    }

    PhotonValue build_game_properties_snapshot() const {
        PhotonValue gp = gameProps;
        if (gp.kind != ValueKind::Hashtable) gp = PhotonValue::make_hashtable();
        hashtable_set(gp, PhotonValue::make_byte(kGamePropMaxPlayers),
                      PhotonValue::make_byte(static_cast<uint8_t>(std::clamp(maxPlayers, 0, 255))));
        hashtable_set(gp, PhotonValue::make_byte(kGamePropMaxPlayersInt), PhotonValue::make_i32(maxPlayers));
        hashtable_set(gp, PhotonValue::make_byte(kGamePropIsVisible), PhotonValue::make_bool(isVisible));
        hashtable_set(gp, PhotonValue::make_byte(kGamePropIsOpen), PhotonValue::make_bool(isOpen));
        hashtable_set(gp, PhotonValue::make_byte(kGamePropPlayerCount),
                      PhotonValue::make_byte(static_cast<uint8_t>(std::min<size_t>(active_actor_list().size(), 255))));
        hashtable_set(gp, PhotonValue::make_byte(kGamePropMasterClientId), PhotonValue::make_i32(masterClientId));
        hashtable_set(gp, PhotonValue::make_byte(kGamePropCleanupCacheOnLeave), PhotonValue::make_bool(cleanupCacheOnLeave));
        hashtable_set(gp, PhotonValue::make_byte(kGamePropPlayerTtl), PhotonValue::make_i32(playerTtl));
        hashtable_set(gp, PhotonValue::make_byte(kGamePropEmptyRoomTtl), PhotonValue::make_i32(emptyRoomTtl));
        return gp;
    }

    PhotonValue build_all_actor_properties() const {
        PhotonValue out = PhotonValue::make_hashtable();
        for (const auto& [nr, a] : actors) {
            PhotonValue ap = a.props;
            if (ap.kind != ValueKind::Hashtable) ap = PhotonValue::make_hashtable();
            if (publishUserId && !a.userId.empty()) {
                hashtable_set(ap, PhotonValue::make_byte(kActorPropUserId), PhotonValue::make_string(a.userId));
            }
            if (a.inactive) {
                hashtable_set(ap, PhotonValue::make_byte(kActorPropIsInactive), PhotonValue::make_bool(true));
            }
            hashtable_set(out, PhotonValue::make_i32(nr), ap);
        }
        return out;
    }
};

}  // namespace

struct PhotonLocalServer::Impl {
    SOCKET nameSock       = INVALID_SOCKET;
    SOCKET masterSock     = INVALID_SOCKET;
    SOCKET gameSock       = INVALID_SOCKET;
    SOCKET altNameSock    = INVALID_SOCKET;  // UseAlternativeUdpPorts opcional do Photon (27000)
    SOCKET altMasterSock  = INVALID_SOCKET;  // UseAlternativeUdpPorts opcional do Photon (27001)
    SOCKET altGameSock    = INVALID_SOCKET;  // UseAlternativeUdpPorts opcional do Photon (27002)
    SOCKET tcpNameListen  = INVALID_SOCKET;  // NameServer TCP do Photon (4533)
    SOCKET tcpMasterListen= INVALID_SOCKET;  // MasterServer TCP do Photon (4530)
    SOCKET tcpGameListen  = INVALID_SOCKET;  // GameServer TCP do Photon (4531)
    bool   wsaStarted     = false;

    PhotonServerConfig cfg{};
    uint16_t           nextPeerId  = 1;
    uint64_t           nextGuidSeq = 1;

    std::vector<NetworkAdapterInfo> cachedAdapters;
    uint64_t                        lastAdapterRefresh = 0;

    // Bytes reservados para remontagem de fragmentos (declarado ANTES das tabelas de peers: os destrutores dos peers o atualizam)
    uint64_t fragmentBytesInUse = 0;

    // Tabelas de peers separadas por socket de servidor (a mesma porta de cliente pode diferir; chave por role+epKey)
    std::unordered_map<uint64_t, std::unique_ptr<PeerState>> namePeers;
    std::unordered_map<uint64_t, std::unique_ptr<PeerState>> masterPeers;
    std::unordered_map<uint64_t, std::unique_ptr<PeerState>> gamePeers;

    std::unordered_map<std::string, TokenRecord>                 tokens;
    std::unordered_map<std::string, std::unique_ptr<PhotonRoom>> rooms;

    // Proteções contra abuso (peers sem limite, fragmentos e eco refletor)
    uint64_t refusedDatagrams   = 0;
    uint64_t tcpTxBacklogPeak   = 0;
    double   echoTokens         = 0.0;
    uint64_t echoLastRefillMs   = 0;

    // Contadores de estatística (enviados ao pai de forma atômica/sob lock)
    uint64_t authAccepted  = 0;
    uint64_t eventsRelayed = 0;
    uint64_t packetsIn     = 0;
    uint64_t packetsOut    = 0;

    std::unordered_map<uint64_t, std::unique_ptr<PeerState>>& peers_for(ServerRole role) {
        if (role == ServerRole::NameServer) return namePeers;
        if (role == ServerRole::MasterServer) return masterPeers;
        return gamePeers;
    }

    // No modo Auto o servidor escuta em todas as interfaces, mas só atende loopback/LAN/VPN (nunca a internet pública)
    bool source_allowed(const sockaddr_in& from) const {
        if (cfg.bindScope != PhotonBindScope::Auto) return true;
        return net::is_local_or_vpn_ipv4(from.sin_addr);
    }

    size_t peer_limit() const {
        return cfg.maxPeersPerServer == 0 ? size_t(128) : size_t(cfg.maxPeersPerServer);
    }

    // Balde de fichas para o eco 0x7D de origens desconhecidas (impede usar o servidor como refletor)
    bool take_echo_token() {
        const uint64_t now = GetTickCount64();
        const double rate  = static_cast<double>(std::max<uint32_t>(1, cfg.echoPerSecond));
        if (echoLastRefillMs == 0) {
            echoTokens = rate;
        } else {
            echoTokens = std::min(rate, echoTokens + rate * static_cast<double>(now - echoLastRefillMs) / 1000.0);
        }
        echoLastRefillMs = now;
        if (echoTokens < 1.0) return false;
        echoTokens -= 1.0;
        return true;
    }

    // Escolhe o IP exato pelo qual o cliente que está conectando consegue nos alcançar:
    //  - 127.0.0.1 para instâncias locais de tela dividida NESTE PC
    //  - IP da mesma sub-rede ou da VPN (Radmin 26.x / Tailscale 100.x / ZeroTier / LAN) para amigos remotos!
    std::string resolve_advertised_ip(const sockaddr_in& clientAddr) {
        const uint32_t ipNet = clientAddr.sin_addr.s_addr;
        const uint8_t b0 = static_cast<uint8_t>(ipNet & 0xFF);
        const uint8_t b1 = static_cast<uint8_t>((ipNet >> 8) & 0xFF);
        if (b0 == 127) {
            if (b1 == 10) return "127.10.0.1";  // Amigo remoto via túnel DirectNet -> devolve a rota pelo 127.10.0.1 do Guest
            return "127.0.0.1";
        }
        if (!cfg.advertisedRemoteIpOverride.empty() && LanNetwork::is_valid_ipv4(cfg.advertisedRemoteIpOverride)) {
            return cfg.advertisedRemoteIpOverride;
        }

        const uint64_t now = GetTickCount64();
        if (cachedAdapters.empty() || now - lastAdapterRefresh > 10000) {
            cachedAdapters     = LanNetwork::enumerate_ipv4_adapters();
            lastAdapterRefresh = now;
        }

        // 1. Prefere o adaptador com o mesmo primeiro octeto (casamento exato para Radmin 26.x, Tailscale 100.x, Hamachi 25.x, LAN 192.168.x)
        for (const auto& a : cachedAdapters) {
            in_addr ad{};
            if (inet_pton(AF_INET, a.ipv4.c_str(), &ad) == 1) {
                if ((ad.s_addr & 0xFFu) == b0) {
                    return a.ipv4;
                }
            }
        }
        // 2. Senão, usa a primeira LAN virtual (Tailscale/Radmin/ZeroTier) ou o primeiro adaptador de LAN
        if (!cachedAdapters.empty()) {
            return cachedAdapters.front().ipv4;
        }
        return "127.0.0.1";
    }

    void send_raw_datagram(PeerState& peer, const std::vector<uint8_t>& commandsPayload, uint8_t cmdCount) {
        std::vector<uint8_t> pkt(12 + commandsPayload.size(), 0);
        wr_be16(pkt.data() + 0, peer.peerId);
        pkt[2] = peer.useCrc ? 0xCC : 0x00;
        pkt[3] = cmdCount;
        wr_be32(pkt.data() + 4, now_ms32());
        wr_be32(pkt.data() + 8, peer.useCrc ? 0u : peer.challenge);
        if (!commandsPayload.empty()) {
            std::memcpy(pkt.data() + 12, commandsPayload.data(), commandsPayload.size());
        }
        if (peer.useCrc) {
            const uint32_t crc = photon_crc32(pkt.data(), pkt.size());
            wr_be32(pkt.data() + 8, crc);
        }
        sendto(peer.sock, reinterpret_cast<const char*>(pkt.data()), static_cast<int>(pkt.size()), 0,
               reinterpret_cast<const sockaddr*>(&peer.remoteAddr), sizeof(peer.remoteAddr));
        ++packetsOut;
    }

    void send_ack(PeerState& peer, uint8_t channel, uint32_t ackRelSeq, uint32_t clientSentTime, bool unsequenced = false) {
        std::vector<uint8_t> cmd(20, 0);
        cmd[0] = unsequenced ? kCmdAckUnsequenced : kCmdAck;
        cmd[1] = channel;
        cmd[2] = kFlagUnreliable;
        cmd[3] = 0;
        wr_be32(cmd.data() + 4, 20);
        wr_be32(cmd.data() + 8, 0);
        wr_be32(cmd.data() + 12, ackRelSeq);
        wr_be32(cmd.data() + 16, clientSentTime);
        send_raw_datagram(peer, cmd, 1);
    }

    void send_verify_connect(PeerState& peer) {
        const uint32_t seq = ++peer.outReliableSeq[kControlChannel];
        std::vector<uint8_t> cmd(44, 0);
        cmd[0] = kCmdVerifyConnect;
        cmd[1] = kControlChannel;
        cmd[2] = kFlagReliable;
        cmd[3] = 4;
        wr_be32(cmd.data() + 4, 44);
        wr_be32(cmd.data() + 8, seq);
        wr_be16(cmd.data() + 12, peer.peerId);  // Offset exato [12..13] conferido em NCommand.Initialize!
        cmd[14] = 2;                            // channelCount
        wr_be16(cmd.data() + 16, 1200);         // MTU
        wr_be32(cmd.data() + 18, 0x00008000u);  // windowSize
        send_raw_datagram(peer, cmd, 1);
        peer.resendQueue.push_back(PendingReliable{kControlChannel, seq, cmd, GetTickCount64(), 0});
    }

    void queue_tcp_bytes(PeerState& peer, const uint8_t* data, size_t len) {
        if (!peer.isTcp || peer.sock == INVALID_SOCKET || !data || len == 0) return;
        if (peer.tcpOverflow) return;
        // Cliente que não lê (jogo travado) não pode fazer a memória crescer sem fim: passou de 4 MB parados, a fila
        // é descartada e a conexão cai (o jogo reconecta, como numa queda de rede)
        constexpr size_t kMaxTcpTxBacklog = 4u * 1024 * 1024;
        if (peer.tcpTxBuf.size() + len > kMaxTcpTxBacklog) {
            peer.tcpOverflow = true;
            std::vector<uint8_t>().swap(peer.tcpTxBuf);
            Logger::instance().warn("Photon", "Cliente TCP parou de ler as respostas (fila acima de 4 MB); conexão derrubada.");
            return;
        }
        peer.tcpTxBuf.insert(peer.tcpTxBuf.end(), data, data + len);
        if (peer.tcpTxBuf.size() > tcpTxBacklogPeak) tcpTxBacklogPeak = peer.tcpTxBuf.size();
        // Durante a leitura de uma rajada as respostas se acumulam e saem num send() só no fim
        if (!peer.tcpBatching) flush_tcp_tx(peer);
    }

    void flush_tcp_tx(PeerState& peer) {
        if (!peer.isTcp || peer.sock == INVALID_SOCKET || peer.tcpTxBuf.empty() || peer.tcpOverflow) return;
        const int sent = send(peer.sock, reinterpret_cast<const char*>(peer.tcpTxBuf.data()),
                              static_cast<int>(peer.tcpTxBuf.size()), 0);
        if (sent > 0) {
            peer.tcpTxBuf.erase(peer.tcpTxBuf.begin(), peer.tcpTxBuf.begin() + sent);
            ++packetsOut;
        }
    }

    // Monta um fragmento (já confirmado e sem repetição); quando a mensagem fica completa, executa
    void process_fragment_cmd(PeerState& peer, uint8_t chanId, const uint8_t* cmdPtr, uint32_t cmdLen) {
        if (cmdLen < 32 || !peer.connected) return;  // Fragmento só de peer já conectado
        const uint32_t startSeq  = rd_be32(cmdPtr + 12);
        const uint32_t fragCount = rd_be32(cmdPtr + 16);
        const uint32_t fragNum   = rd_be32(cmdPtr + 20);
        const uint32_t totalLen  = rd_be32(cmdPtr + 24);
        const uint32_t fragOff   = rd_be32(cmdPtr + 28);
        const uint32_t chunkLen  = cmdLen - 32;

        if (fragCount == 0 || fragCount > 512 || fragNum >= fragCount || totalLen == 0 ||
            totalLen > 2 * 1024 * 1024 ||
            static_cast<uint64_t>(fragOff) + static_cast<uint64_t>(chunkLen) > static_cast<uint64_t>(totalLen)) {
            return;
        }
        const uint64_t fKey = (static_cast<uint64_t>(chanId) << 32) | startSeq;
        if (peer.fragments.find(fKey) == peer.fragments.end()) {
            // Até 32 remontagens por peer E um teto global de memória para todos os peers juntos
            if (peer.fragments.size() >= 32 ||
                fragmentBytesInUse + totalLen > static_cast<uint64_t>(cfg.maxFragmentBytes)) {
                ++refusedDatagrams;
                return;
            }
        }
        auto& fa = peer.fragments[fKey];
        if (fa.fragCount == 0) {
            fragmentBytesInUse += totalLen;
            fa.totalLength = totalLen;
            fa.fragCount   = fragCount;
            fa.gotPart.assign(fragCount, false);
            fa.buffer.assign(totalLen, 0);
            fa.createdTick = GetTickCount64();
        } else if (fa.totalLength != totalLen || fa.fragCount != fragCount) {
            return;
        }
        if (fragNum < fa.gotPart.size() && !fa.gotPart[fragNum] &&
            static_cast<uint64_t>(fragOff) + static_cast<uint64_t>(chunkLen) <= fa.buffer.size()) {
            std::memcpy(fa.buffer.data() + fragOff, cmdPtr + 32, chunkLen);
            fa.gotPart[fragNum] = true;
            ++fa.received;
        }
        if (fa.received >= fa.fragCount) {
            std::vector<uint8_t> complete = std::move(fa.buffer);
            peer.release_fragment(fa);
            peer.fragments.erase(fKey);
            dispatch_photon_message(peer, complete.data(), complete.size(), chanId, true);
        }
    }

    void process_reliable_cmd(PeerState& peer, uint8_t type, uint8_t chanId, const uint8_t* cmdPtr, uint32_t cmdLen) {
        if (type == kCmdSendFragment || type == kCmdSendFragmentUnsequenced) {
            process_fragment_cmd(peer, chanId, cmdPtr, cmdLen);
        } else if (cmdLen >= 12) {
            dispatch_photon_message(peer, cmdPtr + 12, cmdLen - 12, chanId, true);
        }
    }

    // Executa os comandos guardados do canal em ordem e segue de onde parou (buraco que não fecha em 1,5 s)
    void flush_held_reliable(PeerState& peer, uint8_t chanId) {
        auto& held = peer.heldReliable[chanId];
        while (!held.empty()) {
            auto it = held.begin();
            PeerState::HeldReliable hc = std::move(it->second);
            const uint32_t seq = it->first;
            held.erase(it);
            peer.heldBytes -= std::min(peer.heldBytes, hc.bytes.size());
            peer.nextInOrderSeq[chanId] = seq + 1;
            process_reliable_cmd(peer, hc.type, chanId, hc.bytes.data(), static_cast<uint32_t>(hc.bytes.size()));
        }
        peer.heldSinceTick.erase(chanId);
    }

    // Antes cada comando confiável era executado na ordem em que CHEGAVA: com um pacote perdido o seguinte passava na
    // frente do reenvio. Agora segue a sequência do canal; o que chega adiantado espera o buraco ser preenchido.
    void deliver_reliable_in_order(PeerState& peer, uint8_t type, uint8_t chanId, uint32_t relSeq,
                                   const uint8_t* cmdPtr, uint32_t cmdLen) {
        uint32_t& next = peer.nextInOrderSeq[chanId];
        if (next == 0) next = relSeq;
        if (relSeq < next) {  // atrasado demais (o buraco já foi liberado): executa assim mesmo
            process_reliable_cmd(peer, type, chanId, cmdPtr, cmdLen);
            return;
        }
        if (relSeq > next) {
            auto& held = peer.heldReliable[chanId];
            if (held.size() >= 512 || peer.heldBytes + cmdLen > 4u * 1024 * 1024) {
                flush_held_reliable(peer, chanId);  // cliente muito adiantado: não segura memória sem fim
                process_reliable_cmd(peer, type, chanId, cmdPtr, cmdLen);
                peer.nextInOrderSeq[chanId] = relSeq + 1;
                return;
            }
            if (held.empty()) peer.heldSinceTick[chanId] = GetTickCount64();
            PeerState::HeldReliable hc;
            hc.type = type;
            hc.bytes.assign(cmdPtr, cmdPtr + cmdLen);
            peer.heldBytes += hc.bytes.size();
            held.emplace(relSeq, std::move(hc));
            return;
        }
        process_reliable_cmd(peer, type, chanId, cmdPtr, cmdLen);
        ++next;
        auto& held = peer.heldReliable[chanId];
        for (auto it = held.find(next); it != held.end(); it = held.find(next)) {
            PeerState::HeldReliable hc = std::move(it->second);
            held.erase(it);
            peer.heldBytes -= std::min(peer.heldBytes, hc.bytes.size());
            ++next;
            process_reliable_cmd(peer, hc.type, chanId, hc.bytes.data(), static_cast<uint32_t>(hc.bytes.size()));
        }
        if (held.empty()) peer.heldSinceTick.erase(chanId);
        else peer.heldSinceTick[chanId] = GetTickCount64();
    }

    void send_photon_payload(PeerState& peer, const std::vector<uint8_t>& payload, uint8_t channel, bool reliable) {
        if (peer.isTcp) {
            // Enquadramento TCP do TPeer do Photon conferido (Photon3Unity3D.dll 0x39ed8 / SocketTcp.ReceiveLoop 0x126a2):
            //   [0]=0xFB, [1..4]=BE32(7 + payload.size()), [5]=channel, [6]=0(rel)/1(unrel), [7..]=payload
            const uint32_t totalLen = static_cast<uint32_t>(7 + payload.size());
            std::vector<uint8_t> frame(totalLen, 0);
            frame[0] = 0xFB;
            wr_be32(frame.data() + 1, totalLen);
            frame[5] = channel;
            frame[6] = reliable ? 0u : 1u;
            if (!payload.empty()) std::memcpy(frame.data() + 7, payload.data(), payload.size());
            queue_tcp_bytes(peer, frame.data(), frame.size());
            return;
        }

        constexpr size_t kMaxSingleChunk = 1100;
        if (!reliable && payload.size() <= kMaxSingleChunk) {
            const uint32_t relSeq   = peer.outReliableSeq[channel];
            const uint32_t unrelSeq = ++peer.outUnreliableSeq[channel];
            std::vector<uint8_t> cmd(16 + payload.size(), 0);
            cmd[0] = kCmdSendUnreliable;
            cmd[1] = channel;
            cmd[2] = kFlagUnreliable;
            cmd[3] = 0;
            wr_be32(cmd.data() + 4, static_cast<uint32_t>(cmd.size()));
            wr_be32(cmd.data() + 8, relSeq);
            wr_be32(cmd.data() + 12, unrelSeq);
            std::memcpy(cmd.data() + 16, payload.data(), payload.size());
            send_raw_datagram(peer, cmd, 1);
            return;
        }

        if (payload.size() <= kMaxSingleChunk) {
            const uint32_t seq = ++peer.outReliableSeq[channel];
            std::vector<uint8_t> cmd(12 + payload.size(), 0);
            cmd[0] = kCmdSendReliable;
            cmd[1] = channel;
            cmd[2] = kFlagReliable;
            cmd[3] = 0;
            wr_be32(cmd.data() + 4, static_cast<uint32_t>(cmd.size()));
            wr_be32(cmd.data() + 8, seq);
            std::memcpy(cmd.data() + 12, payload.data(), payload.size());
            send_raw_datagram(peer, cmd, 1);
            peer.resendQueue.push_back(PendingReliable{channel, seq, cmd, GetTickCount64(), 0});
            return;
        }

        // Fragmenta mensagens confiáveis grandes em blocos seguros para o MTU
        const uint32_t totalLen  = static_cast<uint32_t>(payload.size());
        const uint32_t fragCount = (totalLen + static_cast<uint32_t>(kMaxSingleChunk) - 1) / static_cast<uint32_t>(kMaxSingleChunk);
        const uint32_t startSeq  = peer.outReliableSeq[channel] + 1;
        for (uint32_t f = 0; f < fragCount; ++f) {
            const uint32_t seq    = ++peer.outReliableSeq[channel];
            const uint32_t offset = f * static_cast<uint32_t>(kMaxSingleChunk);
            const uint32_t chunk  = std::min<uint32_t>(static_cast<uint32_t>(kMaxSingleChunk), totalLen - offset);
            std::vector<uint8_t> cmd(32 + chunk, 0);
            cmd[0] = kCmdSendFragment;
            cmd[1] = channel;
            cmd[2] = kFlagReliable;
            cmd[3] = 0;
            wr_be32(cmd.data() + 4, 32 + chunk);
            wr_be32(cmd.data() + 8, seq);
            wr_be32(cmd.data() + 12, startSeq);
            wr_be32(cmd.data() + 16, fragCount);
            wr_be32(cmd.data() + 20, f);
            wr_be32(cmd.data() + 24, totalLen);
            wr_be32(cmd.data() + 28, offset);
            std::memcpy(cmd.data() + 32, payload.data() + offset, chunk);
            send_raw_datagram(peer, cmd, 1);
            peer.resendQueue.push_back(PendingReliable{channel, seq, cmd, GetTickCount64(), 0});
        }
    }

    void send_op_response(PeerState& peer, const OperationResponse& resp, bool internal = false, bool encrypt = false, uint8_t channel = 0) {
        std::vector<uint8_t> body = serialize_operation_response(peer.protoVer, resp);
        uint8_t msgType = internal ? kMsgInternalOpResponse : kMsgOperationResponse;
        if (encrypt && peer.crypto.is_ready()) {
            std::vector<uint8_t> enc;
            if (peer.crypto.encrypt(body.data(), body.size(), enc)) {
                body = std::move(enc);
                msgType |= 0x80u;
            }
        }
        std::vector<uint8_t> msg(2 + body.size());
        msg[0] = 0xF3;
        msg[1] = msgType;
        if (!body.empty()) std::memcpy(msg.data() + 2, body.data(), body.size());
        send_photon_payload(peer, msg, channel, true);
    }

    void send_event(PeerState& peer, const EventData& ev, uint8_t channel = 0, bool reliable = true) {
        const std::vector<uint8_t> body = serialize_event_data(peer.protoVer, ev);
        std::vector<uint8_t> msg(2 + body.size());
        msg[0] = 0xF3;
        msg[1] = kMsgEvent;
        if (!body.empty()) std::memcpy(msg.data() + 2, body.data(), body.size());
        send_photon_payload(peer, msg, channel, reliable);
    }

    void send_lobby_game_list(PeerState& peer) {
        const std::string bucket = peer.appId + "|" + peer.appVersion;
        PhotonValue gameList = PhotonValue::make_hashtable();
        for (const auto& [rk, roomPtr] : rooms) {
            if (!roomPtr || roomPtr->bucket != bucket) continue;
            if (!roomPtr->isVisible || roomPtr->actors.empty()) continue;
            if (!peer.lobbyName.empty() && roomPtr->lobbyName != peer.lobbyName) continue;
            hashtable_set(gameList, PhotonValue::make_string(roomPtr->name), roomPtr->build_game_properties_snapshot());
        }
        EventData ev;
        ev.code = kEvGameList;
        ev.params[kParamGameList] = std::move(gameList);
        send_event(peer, ev, 0, true);
    }

    void broadcast_room_event(PhotonRoom& room, const EventData& ev, int32_t excludeActorNr,
                              uint8_t channel, bool reliable, uint8_t interestGroup = 0) {
        for (const auto& [nr, actor] : room.actors) {
            if (actor.inactive || nr == excludeActorNr || actor.peerEpKey == 0) continue;
            auto it = gamePeers.find(actor.peerEpKey);
            if (it == gamePeers.end() || !it->second) continue;
            if (interestGroup != 0 && it->second->subscribedGroups.count(interestGroup) == 0) continue;
            send_event(*it->second, ev, channel, reliable);
            ++eventsRelayed;
        }
    }

    void remove_peer_from_room(PeerState& peer) {
        if (peer.roomKey.empty() || peer.actorNr <= 0) return;
        auto it = rooms.find(peer.roomKey);
        const int32_t leavingNr = peer.actorNr;
        peer.roomKey.clear();
        peer.actorNr = 0;
        if (it == rooms.end() || !it->second) return;

        PhotonRoom& room = *it->second;
        auto ait = room.actors.find(leavingNr);
        if (ait == room.actors.end()) return;

        if (room.playerTtl > 0) {
            ait->second.inactive  = true;
            ait->second.peerEpKey = 0;
            ait->second.inactiveSinceTick = GetTickCount64();
        } else {
            room.actors.erase(ait);
            if (room.cleanupCacheOnLeave) {
                room.eventCache.erase(
                    std::remove_if(room.eventCache.begin(), room.eventCache.end(),
                                   [&](const CachedEvent& ce) {
                                       return !ce.isGlobal && ce.senderActorNr == leavingNr;
                                   }),
                    room.eventCache.end());
                room.recount_cache_bytes();
            }
        }

        // Elege um novo MasterClient se precisar
        const auto remaining = room.active_actor_list();
        if (room.masterClientId == leavingNr) {
            room.masterClientId = remaining.empty() ? 0 : remaining.front();
        }

        if (!remaining.empty()) {
            EventData ev;
            ev.code = kEvLeave;
            ev.params[kParamActorNr]       = PhotonValue::make_i32(leavingNr);
            ev.params[kParamActorList]     = PhotonValue::make_i32_array(remaining);
            ev.params[kParamMasterClientId]= PhotonValue::make_i32(room.masterClientId);
            if (room.playerTtl > 0) {
                ev.params[kParamIsInactive] = PhotonValue::make_bool(true);
            }
            broadcast_room_event(room, ev, leavingNr, 0, true);
        } else if (room.emptyRoomTtl <= 0) {
            rooms.erase(it);
        }
    }

    std::string ensure_user_id_and_token(PeerState& peer, const ParamMap& params) {
        // Resolve primeiro a partir do token existente (ex.: Authenticate no MasterServer/GameServer)
        if (auto it = params.find(kParamToken); it != params.end()) {
            const std::string tok = it->second.as_string();
            if (!tok.empty()) {
                peer.token = tok;
                if (auto tit = tokens.find(tok); tit != tokens.end()) {
                    if (peer.appId.empty()) peer.appId = tit->second.appId;
                    if (peer.appVersion.empty()) peer.appVersion = tit->second.appVersion;
                    if (peer.userId.empty()) peer.userId = tit->second.userId;
                    if (peer.nickName.empty()) peer.nickName = tit->second.nickName;
                }
            }
        }
        if (auto it = params.find(kParamAppId); it != params.end() && !it->second.as_string().empty()) {
            peer.appId = it->second.as_string();
        }
        if (auto it = params.find(kParamAppVersion); it != params.end() && !it->second.as_string().empty()) {
            peer.appVersion = it->second.as_string();
        }
        if (auto it = params.find(kParamUserId); it != params.end() && !it->second.as_string().empty()) {
            peer.userId = it->second.as_string();
        }
        if (auto it = params.find(kParamNickName); it != params.end() && !it->second.as_string().empty()) {
            peer.nickName = it->second.as_string();
        }
        if (peer.userId.empty()) {
            peer.userId = "SF_" + make_guid_like(++nextGuidSeq);
        }
        if (peer.token.empty()) {
            peer.token = "SFTOK_" + make_guid_like(++nextGuidSeq);
        }
        // Cache limitado: token gigante não é guardado, e com 512 tokens o mais antigo sai para dar lugar ao novo
        // (antes guardava tudo que o cliente mandasse e só limpava os de mais de 1 hora)
        constexpr size_t kMaxTokens = 512;
        constexpr size_t kMaxTokenLen = 256;
        if (peer.token.size() <= kMaxTokenLen) {
            if (tokens.find(peer.token) == tokens.end() && tokens.size() >= kMaxTokens) {
                auto oldest = tokens.begin();
                for (auto tit = tokens.begin(); tit != tokens.end(); ++tit) {
                    if (tit->second.createdTick < oldest->second.createdTick) oldest = tit;
                }
                tokens.erase(oldest);
            }
            tokens[peer.token] = TokenRecord{peer.appId, peer.appVersion, peer.userId, peer.nickName, GetTickCount64()};
        }
        return peer.token;
    }

    void handle_internal_op(PeerState& peer, const OperationRequest& req) {
        // OpCode 0: InitEncryption Diffie-Hellman (param 1 = clientPublicKey)
        if (req.opCode == 0) {
            OperationResponse resp;
            resp.opCode     = 0;
            resp.returnCode = kErrOk;
            auto it = req.params.find(1);
            if (it != req.params.end() && it->second.kind == ValueKind::ByteArray && !it->second.bytes.empty()) {
                std::vector<uint8_t> serverPub;
                if (peer.crypto.init_from_client_public_key(it->second.bytes, serverPub)) {
                    resp.params[1] = PhotonValue::make_bytes(std::move(serverPub));
                    send_op_response(peer, resp, true, false);
                    return;
                }
            }
            resp.returnCode = -1;
            send_op_response(peer, resp, true, false);
            return;
        }
        OperationResponse resp;
        resp.opCode     = req.opCode;
        resp.returnCode = kErrOk;
        send_op_response(peer, resp, true, false);
    }

    void handle_name_server_op(PeerState& peer, const OperationRequest& req, bool wasEncrypted) {
        const std::string advIp = resolve_advertised_ip(peer.remoteAddr);
        const uint16_t mPort = peer.isTcp ? cfg.tcpMasterPort : cfg.masterServerPort;
        const std::string masterEndpoint = advIp + ":" + std::to_string(mPort);

        if (req.opCode == kOpGetRegions) {
            if (auto it = req.params.find(kParamAppId); it != req.params.end()) peer.appId = it->second.as_string();
            OperationResponse resp;
            resp.opCode     = kOpGetRegions;
            resp.returnCode = kErrOk;
            resp.params[kParamRegion]  = PhotonValue::make_str_array({"sa", "us", "eu", "asia"});
            resp.params[kParamAddress] = PhotonValue::make_str_array({masterEndpoint, masterEndpoint, masterEndpoint, masterEndpoint});
            send_op_response(peer, resp, false, wasEncrypted);
            return;
        }

        if (req.opCode == kOpAuthenticate || req.opCode == kOpAuthenticateOnce) {
            const std::string tok = ensure_user_id_and_token(peer, req.params);
            ++authAccepted;
            Logger::instance().info(
                "Photon",
                "NameServer accepted auth (op=" + std::to_string(req.opCode) +
                    ", userId=" + peer.userId + ", app=" + peer.appId.substr(0, 8) +
                    " -> Master " + masterEndpoint + ")");
            OperationResponse resp;
            resp.opCode     = req.opCode;
            resp.returnCode = kErrOk;
            resp.params[kParamAddress]  = PhotonValue::make_string(masterEndpoint);
            resp.params[kParamToken]    = PhotonValue::make_string(tok);
            resp.params[kParamUserId]   = PhotonValue::make_string(peer.userId);
            resp.params[kParamPosition] = PhotonValue::make_i32(0);
            send_op_response(peer, resp, false, wasEncrypted);
            return;
        }

        OperationResponse resp;
        resp.opCode     = req.opCode;
        resp.returnCode = kErrOk;
        send_op_response(peer, resp, false, wasEncrypted);
    }

    void handle_master_server_op(PeerState& peer, const OperationRequest& req, bool wasEncrypted) {
        const std::string advIp = resolve_advertised_ip(peer.remoteAddr);
        const uint16_t gPort = peer.isTcp ? cfg.tcpGamePort : cfg.gameServerPort;
        const std::string gameEndpoint = advIp + ":" + std::to_string(gPort);
        const std::string bucket = peer.appId + "|" + peer.appVersion;

        switch (req.opCode) {
            case kOpAuthenticate:
            case kOpAuthenticateOnce: {
                const std::string tok = ensure_user_id_and_token(peer, req.params);
                OperationResponse resp;
                resp.opCode     = req.opCode;
                resp.returnCode = kErrOk;
                resp.params[kParamToken]    = PhotonValue::make_string(tok);
                resp.params[kParamUserId]   = PhotonValue::make_string(peer.userId);
                resp.params[kParamPosition] = PhotonValue::make_i32(0);
                if (!peer.nickName.empty()) {
                    resp.params[kParamNickName] = PhotonValue::make_string(peer.nickName);
                }
                send_op_response(peer, resp, false, wasEncrypted);

                // Envia o evento AppStats como o MasterServer do Photon Cloud faz
                EventData statsEv;
                statsEv.code = kEvAppStats;
                statsEv.params[kParamPeerCount]       = PhotonValue::make_i32(static_cast<int32_t>(gamePeers.size()));
                statsEv.params[kParamMasterPeerCount] = PhotonValue::make_i32(static_cast<int32_t>(masterPeers.size()));
                statsEv.params[kParamGameCount]       = PhotonValue::make_i32(static_cast<int32_t>(rooms.size()));
                send_event(peer, statsEv, 0, true);
                return;
            }
            case kOpJoinLobby: {
                if (auto it = req.params.find(kParamLobbyName); it != req.params.end()) peer.lobbyName = it->second.as_string();
                if (auto it = req.params.find(kParamLobbyType); it != req.params.end()) peer.lobbyType = static_cast<uint8_t>(it->second.as_int());
                peer.inLobby = true;
                OperationResponse resp;
                resp.opCode     = kOpJoinLobby;
                resp.returnCode = kErrOk;
                send_op_response(peer, resp, false, false);
                send_lobby_game_list(peer);
                return;
            }
            case kOpLeaveLobby: {
                peer.inLobby = false;
                OperationResponse resp;
                resp.opCode     = kOpLeaveLobby;
                resp.returnCode = kErrOk;
                send_op_response(peer, resp, false, false);
                return;
            }
            case kOpGetGameList: {
                OperationResponse resp;
                resp.opCode     = kOpGetGameList;
                resp.returnCode = kErrOk;
                PhotonValue gameList = PhotonValue::make_hashtable();
                for (const auto& [rk, roomPtr] : rooms) {
                    if (!roomPtr || roomPtr->bucket != bucket || !roomPtr->isVisible) continue;
                    hashtable_set(gameList, PhotonValue::make_string(roomPtr->name), roomPtr->build_game_properties_snapshot());
                }
                resp.params[kParamGameList] = std::move(gameList);
                send_op_response(peer, resp, false, false);
                return;
            }
            case kOpFindFriends: {
                OperationResponse resp;
                resp.opCode     = kOpFindFriends;
                resp.returnCode = kErrOk;
                std::vector<bool> online;
                std::vector<std::string> roomIds;
                if (auto it = req.params.find(1); it != req.params.end() && it->second.kind == ValueKind::StringArray) {
                    for (const auto& uid : it->second.strArr) {
                        bool isOn = false;
                        std::string rName;
                        for (const auto& [rk, roomPtr] : rooms) {
                            if (!roomPtr || roomPtr->bucket != bucket) continue;
                            for (const auto& [anr, a] : roomPtr->actors) {
                                if (!a.inactive && a.userId == uid) { isOn = true; rName = roomPtr->name; break; }
                            }
                            if (isOn) break;
                        }
                        if (!isOn) {
                            for (const auto& [ek, mp] : masterPeers) {
                                if (mp && mp->userId == uid) { isOn = true; break; }
                            }
                        }
                        online.push_back(isOn);
                        roomIds.push_back(rName);
                    }
                }
                PhotonValue onArr; onArr.kind = ValueKind::BoolArray; onArr.boolArr = std::move(online);
                resp.params[1] = std::move(onArr);
                resp.params[2] = PhotonValue::make_str_array(std::move(roomIds));
                send_op_response(peer, resp, false, false);
                return;
            }
            case kOpCreateGame: {
                std::string roomName;
                if (auto it = req.params.find(kParamRoomName); it != req.params.end()) roomName = it->second.as_string();
                if (roomName.empty()) roomName = make_guid_like(++nextGuidSeq);

                const std::string rKey = bucket + "|" + roomName;
                if (auto rit = rooms.find(rKey); rit != rooms.end() && rit->second && !rit->second->actors.empty()) {
                    OperationResponse resp;
                    resp.opCode       = kOpCreateGame;
                    resp.returnCode   = kErrGameAlreadyExists;
                    resp.debugMessage = "A game with the specified id already exists.";
                    send_op_response(peer, resp, false, false);
                    return;
                }

                OperationResponse resp;
                resp.opCode     = kOpCreateGame;
                resp.returnCode = kErrOk;
                resp.params[kParamRoomName] = PhotonValue::make_string(roomName);
                resp.params[kParamAddress]  = PhotonValue::make_string(gameEndpoint);
                resp.params[kParamToken]    = PhotonValue::make_string(ensure_user_id_and_token(peer, req.params));
                send_op_response(peer, resp, false, false);
                return;
            }
            case kOpJoinGame: {
                std::string roomName;
                if (auto it = req.params.find(kParamRoomName); it != req.params.end()) roomName = it->second.as_string();
                const int32_t joinMode = (req.params.count(kParamJoinMode) ? req.params.at(kParamJoinMode).as_int(0) : 0);
                if (roomName.empty()) roomName = make_guid_like(++nextGuidSeq);

                const std::string rKey = bucket + "|" + roomName;
                const bool exists = (rooms.find(rKey) != rooms.end() && rooms[rKey] != nullptr);
                if (!exists && joinMode == 0) {
                    OperationResponse resp;
                    resp.opCode       = kOpJoinGame;
                    resp.returnCode   = kErrGameDoesNotExist;
                    resp.debugMessage = "Game does not exist";
                    send_op_response(peer, resp, false, false);
                    return;
                }

                OperationResponse resp;
                resp.opCode     = kOpJoinGame;
                resp.returnCode = kErrOk;
                resp.params[kParamRoomName] = PhotonValue::make_string(roomName);
                resp.params[kParamAddress]  = PhotonValue::make_string(gameEndpoint);
                resp.params[kParamToken]    = PhotonValue::make_string(ensure_user_id_and_token(peer, req.params));
                send_op_response(peer, resp, false, false);
                return;
            }
            case kOpJoinRandomGame: {
                // Procura qualquer sala aberta e visível no mesmo bucket appId/appVersion
                std::string matchedName;
                for (const auto& [rk, roomPtr] : rooms) {
                    if (!roomPtr || roomPtr->bucket != bucket) continue;
                    if (!roomPtr->isOpen || !roomPtr->isVisible) continue;
                    const size_t activeCnt = roomPtr->active_actor_list().size();
                    if (roomPtr->maxPlayers > 0 && static_cast<int32_t>(activeCnt) >= roomPtr->maxPlayers) continue;
                    matchedName = roomPtr->name;
                    break;
                }
                if (matchedName.empty()) {
                    const bool createIfNotExists =
                        req.params.count(kParamJoinMode) && req.params.at(kParamJoinMode).as_int(0) == 1;
                    if (createIfNotExists) {
                        matchedName = req.params.count(kParamRoomName) ? req.params.at(kParamRoomName).as_string() : "";
                        if (matchedName.empty()) matchedName = make_guid_like(++nextGuidSeq);
                    } else {
                        OperationResponse resp;
                        resp.opCode       = kOpJoinRandomGame;
                        resp.returnCode   = kErrNoRandomMatch;
                        resp.debugMessage = "No match found";
                        send_op_response(peer, resp, false, false);
                        return;
                    }
                }
                OperationResponse resp;
                resp.opCode     = kOpJoinRandomGame;
                resp.returnCode = kErrOk;
                resp.params[kParamRoomName] = PhotonValue::make_string(matchedName);
                resp.params[kParamAddress]  = PhotonValue::make_string(gameEndpoint);
                resp.params[kParamToken]    = PhotonValue::make_string(ensure_user_id_and_token(peer, req.params));
                send_op_response(peer, resp, false, false);
                return;
            }
            case kOpGetLobbyStats: {
                OperationResponse resp;
                resp.opCode     = kOpGetLobbyStats;
                resp.returnCode = kErrOk;
                resp.params[kParamLobbyName] = PhotonValue::make_str_array({});
                resp.params[kParamLobbyType] = PhotonValue::make_bytes({});
                resp.params[kParamPeerCount] = PhotonValue::make_i32_array({});
                resp.params[kParamGameCount] = PhotonValue::make_i32_array({});
                send_op_response(peer, resp, false, false);
                return;
            }
            case kOpWebRpc: {
                OperationResponse resp;
                resp.opCode     = kOpWebRpc;
                resp.returnCode = kErrOk;
                if (auto it = req.params.find(209); it != req.params.end()) {
                    resp.params[209] = it->second;  // Devolve o UriPath
                }
                resp.params[207] = PhotonValue::make_byte(0);  // WebRpcReturnCode = OK
                resp.params[208] = PhotonValue::make_hashtable();
                send_op_response(peer, resp, false, false);
                return;
            }
            default: {
                OperationResponse resp;
                resp.opCode     = req.opCode;
                resp.returnCode = kErrOk;
                send_op_response(peer, resp, false, false);
                return;
            }
        }
    }

    void apply_room_property_keys(PhotonRoom& room, const PhotonValue& props) {
        if (props.kind != ValueKind::Hashtable && props.kind != ValueKind::Dictionary) return;
        for (const auto& [k, v] : props.entries) {
            if (k.kind == ValueKind::Byte || k.kind == ValueKind::Int32) {
                const int32_t id = k.as_int(-1);
                if (id == kGamePropMaxPlayers || id == kGamePropMaxPlayersInt) room.maxPlayers = v.as_int(room.maxPlayers);
                else if (id == kGamePropIsVisible) room.isVisible = v.as_bool(room.isVisible);
                else if (id == kGamePropIsOpen) room.isOpen = v.as_bool(room.isOpen);
                else if (id == kGamePropCleanupCacheOnLeave) room.cleanupCacheOnLeave = v.as_bool(room.cleanupCacheOnLeave);
                else if (id == kGamePropMasterClientId && v.as_int(0) > 0) {
                    // Só passa o MasterClient para um ator que está mesmo na sala (senão a sala fica sem dono)
                    const int32_t nr = v.as_int(0);
                    if (auto ait = room.actors.find(nr); ait != room.actors.end() && !ait->second.inactive) {
                        room.masterClientId = nr;
                    }
                }
                else if (id == kGamePropPlayerTtl) room.playerTtl = v.as_int(room.playerTtl);
                else if (id == kGamePropEmptyRoomTtl) room.emptyRoomTtl = v.as_int(room.emptyRoomTtl);
            }
        }
    }

    void handle_game_server_op(PeerState& peer, const OperationRequest& req, uint8_t channel, bool wasEncrypted, bool wasReliable) {
        const std::string bucket = peer.appId + "|" + peer.appVersion;

        switch (req.opCode) {
            case kOpAuthenticate:
            case kOpAuthenticateOnce: {
                const std::string tok = ensure_user_id_and_token(peer, req.params);
                OperationResponse resp;
                resp.opCode     = req.opCode;
                resp.returnCode = kErrOk;
                resp.params[kParamToken]  = PhotonValue::make_string(tok);
                resp.params[kParamUserId] = PhotonValue::make_string(peer.userId);
                send_op_response(peer, resp, false, wasEncrypted);
                return;
            }
            case kOpCreateGame:
            case kOpJoinGame: {
                std::string roomName;
                if (auto it = req.params.find(kParamRoomName); it != req.params.end()) roomName = it->second.as_string();
                if (roomName.empty()) roomName = make_guid_like(++nextGuidSeq);

                const int32_t joinMode = req.params.count(kParamJoinMode) ? req.params.at(kParamJoinMode).as_int(0) : 0;
                const bool allowCreate = (req.opCode == kOpCreateGame) || (joinMode == 1) || (joinMode == 2);
                const std::string rKey = bucket + "|" + roomName;
                // Entrar em outra sala sem sair da anterior deixava um ator fantasma lá (sala nunca expirava,
                // MasterClient preso nele, eventos ainda indo para este cliente).
                if (!peer.roomKey.empty() && peer.roomKey != rKey) {
                    remove_peer_from_room(peer);
                }

                auto rit = rooms.find(rKey);
                if (rit == rooms.end() || !rit->second) {
                    if (!allowCreate) {
                        OperationResponse resp;
                        resp.opCode       = req.opCode;
                        resp.returnCode   = kErrGameDoesNotExist;
                        resp.debugMessage = "Game does not exist";
                        send_op_response(peer, resp, false, false);
                        return;
                    }
                    auto room = std::make_unique<PhotonRoom>();
                    room->key       = rKey;
                    room->bucket    = bucket;
                    room->name      = roomName;
                    room->lobbyName = req.params.count(kParamLobbyName) ? req.params.at(kParamLobbyName).as_string() : "";
                    room->lobbyType = static_cast<uint8_t>(req.params.count(kParamLobbyType) ? req.params.at(kParamLobbyType).as_int(0) : 0);
                    if (req.params.count(kParamCleanupCacheOnLeave)) room->cleanupCacheOnLeave = req.params.at(kParamCleanupCacheOnLeave).as_bool(true);
                    if (req.params.count(kParamPlayerTtl)) room->playerTtl = req.params.at(kParamPlayerTtl).as_int(0);
                    if (req.params.count(kParamEmptyRoomTtl)) room->emptyRoomTtl = req.params.at(kParamEmptyRoomTtl).as_int(0);
                    if (auto gpit = req.params.find(kParamGameProperties); gpit != req.params.end()) {
                        hashtable_merge(room->gameProps, gpit->second, true);
                        apply_room_property_keys(*room, gpit->second);
                    }
                    room->lastActivityTick = GetTickCount64();
                    Logger::instance().info("Photon", "Created GameServer room '" + roomName + "' (app=" + peer.appId.substr(0, 8) + ")");
                    rit = rooms.emplace(rKey, std::move(room)).first;
                }

                PhotonRoom& room = *rit->second;
                room.lastActivityTick = GetTickCount64();

                // Verifica se é rejoin ou ator novo
                int32_t assignedNr = 0;
                // O mesmo cliente pedindo a mesma sala de novo (reenvio do jogo): mantém o ator que ele já tem, em vez
                // de criar um segundo e deixar o primeiro como fantasma
                if (peer.roomKey == rKey && peer.actorNr > 0) {
                    auto self = room.actors.find(peer.actorNr);
                    if (self != room.actors.end() && self->second.peerEpKey == peer.epKey) {
                        self->second.inactive = false;
                        assignedNr            = peer.actorNr;
                    }
                }
                if (assignedNr == 0 && (joinMode == 2 || joinMode == 3)) {
                    for (auto& [nr, a] : room.actors) {
                        if (a.userId == peer.userId && a.inactive) {
                            a.inactive  = false;
                            a.peerEpKey = peer.epKey;
                            assignedNr  = nr;
                            break;
                        }
                    }
                }
                if (assignedNr == 0) {
                    if (!room.isOpen && !room.actors.empty()) {
                        OperationResponse resp;
                        resp.opCode       = req.opCode;
                        resp.returnCode   = kErrGameClosed;
                        resp.debugMessage = "Game closed";
                        send_op_response(peer, resp, false, false);
                        return;
                    }
                    const size_t activeCnt = room.active_actor_list().size();
                    if (room.maxPlayers > 0 && static_cast<int32_t>(activeCnt) >= room.maxPlayers) {
                        OperationResponse resp;
                        resp.opCode       = req.opCode;
                        resp.returnCode   = kErrGameFull;
                        resp.debugMessage = "Game full";
                        send_op_response(peer, resp, false, false);
                        return;
                    }
                    assignedNr = room.nextActorNr++;
                    // Garante UserId único dentro da sala mesmo se um jogo não Steam mandar UserIds duplicados
                    std::string effectiveUid = peer.userId;
                    for (const auto& [existingNr, existingActor] : room.actors) {
                        if (!existingActor.inactive && existingActor.userId == effectiveUid) {
                            effectiveUid += "_P" + std::to_string(assignedNr);
                            peer.userId = effectiveUid;
                            break;
                        }
                    }
                    RoomActor actor;
                    actor.actorNr   = assignedNr;
                    actor.peerEpKey = peer.epKey;
                    actor.userId    = effectiveUid;
                    actor.props     = PhotonValue::make_hashtable();
                    if (auto ppit = req.params.find(kParamPlayerProperties); ppit != req.params.end()) {
                        hashtable_merge(actor.props, ppit->second, true);
                    }
                    if (!peer.nickName.empty() && !hashtable_find(actor.props, PhotonValue::make_byte(kActorPropPlayerName))) {
                        hashtable_set(actor.props, PhotonValue::make_byte(kActorPropPlayerName), PhotonValue::make_string(peer.nickName));
                    }
                    if (room.publishUserId) {
                        hashtable_set(actor.props, PhotonValue::make_byte(kActorPropUserId), PhotonValue::make_string(peer.userId));
                    }
                    room.actors[assignedNr] = std::move(actor);
                }

                if (room.masterClientId == 0) room.masterClientId = assignedNr;
                peer.roomKey = rKey;
                peer.actorNr = assignedNr;

                Logger::instance().info(
                    "Photon",
                    "Actor #" + std::to_string(assignedNr) + " (userId=" + peer.userId +
                        ") joined room '" + room.name + "' (total=" + std::to_string(room.actors.size()) + ")");

                const auto actorList = room.active_actor_list();

                // 1. Envia a OperationResponse de CreateGame / JoinGame ao cliente que está entrando
                OperationResponse resp;
                resp.opCode     = req.opCode;
                resp.returnCode = kErrOk;
                resp.params[kParamActorNr]          = PhotonValue::make_i32(assignedNr);
                resp.params[kParamActorList]        = PhotonValue::make_i32_array(actorList);
                resp.params[kParamGameProperties]   = room.build_game_properties_snapshot();
                resp.params[kParamPlayerProperties] = room.build_all_actor_properties();
                send_op_response(peer, resp, false, false);

                // 2. Faz broadcast do EvJoin (255) para TODOS os atores da sala (inclusive quem está entrando, como o Photon especifica)
                EventData joinEv;
                joinEv.code = kEvJoin;
                joinEv.params[kParamActorNr]          = PhotonValue::make_i32(assignedNr);
                joinEv.params[kParamActorList]        = PhotonValue::make_i32_array(actorList);
                joinEv.params[kParamPlayerProperties] = room.actors[assignedNr].props;
                broadcast_room_event(room, joinEv, -1, 0, true);

                // 3. Reenvia todas as entradas do Room Event Cache (Instantiate do PUN2, RPCs em buffer) para quem acabou de entrar!
                for (const auto& ce : room.eventCache) {
                    EventData cev;
                    cev.code = ce.eventCode;
                    if (!ce.isGlobal && ce.senderActorNr > 0) {
                        cev.params[kParamActorNr] = PhotonValue::make_i32(ce.senderActorNr);
                    }
                    if (ce.data.kind != ValueKind::Null) {
                        cev.params[kParamData] = ce.data;
                    }
                    send_event(peer, cev, 0, true);
                    ++eventsRelayed;
                }
                return;
            }
            case kOpRaiseEvent: {
                auto rit = rooms.find(peer.roomKey);
                if (rit == rooms.end() || !rit->second) return;
                PhotonRoom& room = *rit->second;
                room.lastActivityTick = GetTickCount64();

                const uint8_t evCode = static_cast<uint8_t>(req.params.count(kParamCode) ? req.params.at(kParamCode).as_int(0) : 0);
                const uint8_t cacheOp = static_cast<uint8_t>(req.params.count(kParamCache) ? req.params.at(kParamCache).as_int(0) : 0);
                const uint8_t rxGroup = static_cast<uint8_t>(req.params.count(kParamReceiverGroup) ? req.params.at(kParamReceiverGroup).as_int(0) : 0);
                const uint8_t group   = static_cast<uint8_t>(req.params.count(kParamGroup) ? req.params.at(kParamGroup).as_int(0) : 0);
                const PhotonValue dataVal = req.params.count(kParamData) ? req.params.at(kParamData) : PhotonValue::make_null();

                // Trata o EventCaching (AddToRoomCache=4, AddToRoomCacheGlobal=5, RemoveFromRoomCache=6, RemoveForActorsLeft=7)
                if ((cacheOp == 4 || cacheOp == 5) && room.eventCache.size() < kMaxCachedEventsPerRoom) {
                    EventData medida;
                    medida.code = evCode;
                    medida.params[kParamData] = dataVal;
                    const size_t bytes = serialize_event_data(ProtocolVersion::V18, medida).size();
                    if (room.eventCacheBytes + bytes <= kMaxCachedBytesPerRoom) {
                        room.eventCache.push_back(CachedEvent{
                            (cacheOp == 5) ? 0 : peer.actorNr, evCode, group, (cacheOp == 5), dataVal, bytes});
                        room.eventCacheBytes += bytes;
                    } else if (!room.cacheFullWarned) {
                        room.cacheFullWarned = true;
                        Logger::instance().warn("Photon", "Cache de eventos da sala " + room.name +
                                                              " passou de 32 MB; eventos novos não são mais guardados.");
                    }
                } else if (cacheOp == 6) {
                    // Remove os eventos em cache correspondentes (filtro por code/sender/data)
                    std::set<int32_t> targetActors;
                    if (auto tit = req.params.find(kParamActorList); tit != req.params.end() && tit->second.kind == ValueKind::Int32Array) {
                        for (int32_t a : tit->second.i32Arr) targetActors.insert(a);
                    }
                    room.eventCache.erase(
                        std::remove_if(room.eventCache.begin(), room.eventCache.end(),
                                       [&](const CachedEvent& ce) {
                                           if (evCode != 0 && ce.eventCode != evCode) return false;
                                           if (!targetActors.empty() && targetActors.count(ce.senderActorNr) == 0) return false;
                                           // Filtro de dados (como no Photon Server): uma Hashtable no pedido só remove
                                           // eventos cujos dados têm todas aquelas chaves com os mesmos valores. É assim
                                           // que o PUN2 remove a criação de UM objeto destruído.
                                           if (dataVal.kind == ValueKind::Hashtable && !dataVal.entries.empty()) {
                                               for (const auto& [fk, fv] : dataVal.entries) {
                                                   const PhotonValue* cv = hashtable_find(ce.data, fk);
                                                   if (!cv || !cv->equals_key(fv)) return false;
                                               }
                                           }
                                           return true;
                                       }),
                        room.eventCache.end());
                    room.recount_cache_bytes();
                    return;  // Remover do cache não faz broadcast de evento
                } else if (cacheOp == 7) {
                    room.eventCache.erase(
                        std::remove_if(room.eventCache.begin(), room.eventCache.end(),
                                       [&](const CachedEvent& ce) {
                                           return !ce.isGlobal && room.actors.count(ce.senderActorNr) == 0;
                                       }),
                        room.eventCache.end());
                    room.recount_cache_bytes();
                    return;
                }

                EventData outEv;
                outEv.code = evCode;
                outEv.params[kParamActorNr] = PhotonValue::make_i32(peer.actorNr);
                if (dataVal.kind != ValueKind::Null) {
                    outEv.params[kParamData] = dataVal;
                }

                // Mira uma lista específica de atores se ParameterCode.ActorList (252) foi enviado
                if (auto tit = req.params.find(kParamActorList); tit != req.params.end() && tit->second.kind == ValueKind::Int32Array) {
                    for (int32_t targetNr : tit->second.i32Arr) {
                        auto ait = room.actors.find(targetNr);
                        if (ait == room.actors.end() || ait->second.inactive) continue;
                        if (auto pit = gamePeers.find(ait->second.peerEpKey); pit != gamePeers.end() && pit->second) {
                            send_event(*pit->second, outEv, channel, wasReliable);
                            ++eventsRelayed;
                        }
                    }
                    return;
                }

                if (rxGroup == 2) {  // Só o MasterClient
                    auto ait = room.actors.find(room.masterClientId);
                    if (ait != room.actors.end() && !ait->second.inactive) {
                        if (auto pit = gamePeers.find(ait->second.peerEpKey); pit != gamePeers.end() && pit->second) {
                            send_event(*pit->second, outEv, channel, wasReliable);
                            ++eventsRelayed;
                        }
                    }
                    return;
                }

                const int32_t exclude = (rxGroup == 1) ? -1 : peer.actorNr;  // 1=Todos, 0=Outros
                broadcast_room_event(room, outEv, exclude, channel, wasReliable, group);
                return;
            }
            case kOpSetProperties: {
                auto rit = rooms.find(peer.roomKey);
                if (rit == rooms.end() || !rit->second) {
                    OperationResponse resp; resp.opCode = kOpSetProperties; resp.returnCode = -1;
                    send_op_response(peer, resp, false, false);
                    return;
                }
                PhotonRoom& room = *rit->second;
                room.lastActivityTick = GetTickCount64();

                const int32_t targetActor = req.params.count(kParamTargetActorNr) ? req.params.at(kParamTargetActorNr).as_int(0) : 0;
                const bool broadcast      = req.params.count(kParamBroadcast) ? req.params.at(kParamBroadcast).as_bool(true) : true;
                const PhotonValue props   = req.params.count(kParamProperties) ? req.params.at(kParamProperties) : PhotonValue::make_hashtable();

                if (targetActor <= 0) {
                    hashtable_merge(room.gameProps, props, true);
                    apply_room_property_keys(room, props);
                } else if (auto ait = room.actors.find(targetActor); ait != room.actors.end()) {
                    hashtable_merge(ait->second.props, props, true);
                }

                OperationResponse resp;
                resp.opCode     = kOpSetProperties;
                resp.returnCode = kErrOk;
                send_op_response(peer, resp, false, false);

                if (broadcast) {
                    EventData ev;
                    ev.code = kEvPropertiesChanged;
                    ev.params[kParamActorNr]       = PhotonValue::make_i32(peer.actorNr);
                    ev.params[kParamTargetActorNr] = PhotonValue::make_i32(targetActor);
                    ev.params[kParamProperties]    = props;
                    broadcast_room_event(room, ev, -1, 0, true);
                }
                return;
            }
            case kOpGetProperties: {
                auto rit = rooms.find(peer.roomKey);
                OperationResponse resp;
                resp.opCode     = kOpGetProperties;
                resp.returnCode = kErrOk;
                if (rit != rooms.end() && rit->second) {
                    resp.params[kParamGameProperties]   = rit->second->build_game_properties_snapshot();
                    resp.params[kParamPlayerProperties] = rit->second->build_all_actor_properties();
                }
                send_op_response(peer, resp, false, false);
                return;
            }
            case kOpChangeGroups: {
                if (auto it = req.params.find(kParamRemove); it != req.params.end() && it->second.kind == ValueKind::ByteArray) {
                    if (it->second.bytes.empty()) peer.subscribedGroups.clear();
                    else for (uint8_t g : it->second.bytes) peer.subscribedGroups.erase(g);
                }
                if (auto it = req.params.find(kParamAdd); it != req.params.end() && it->second.kind == ValueKind::ByteArray) {
                    for (uint8_t g : it->second.bytes) peer.subscribedGroups.insert(g);
                }
                return;
            }
            case kOpLeave: {
                remove_peer_from_room(peer);
                OperationResponse resp;
                resp.opCode     = kOpLeave;
                resp.returnCode = kErrOk;
                send_op_response(peer, resp, false, false);
                return;
            }
            case kOpGetLobbyStats: {
                OperationResponse resp;
                resp.opCode     = kOpGetLobbyStats;
                resp.returnCode = kErrOk;
                resp.params[kParamLobbyName] = PhotonValue::make_str_array({});
                resp.params[kParamLobbyType] = PhotonValue::make_bytes({});
                resp.params[kParamPeerCount] = PhotonValue::make_i32_array({});
                resp.params[kParamGameCount] = PhotonValue::make_i32_array({});
                send_op_response(peer, resp, false, false);
                return;
            }
            case kOpWebRpc: {
                OperationResponse resp;
                resp.opCode     = kOpWebRpc;
                resp.returnCode = kErrOk;
                if (auto it = req.params.find(209); it != req.params.end()) {
                    resp.params[209] = it->second;  // Devolve o UriPath
                }
                resp.params[207] = PhotonValue::make_byte(0);  // WebRpcReturnCode = OK
                resp.params[208] = PhotonValue::make_hashtable();
                send_op_response(peer, resp, false, false);
                return;
            }
            default: {
                OperationResponse resp;
                resp.opCode     = req.opCode;
                resp.returnCode = kErrOk;
                send_op_response(peer, resp, false, false);
                return;
            }
        }
    }

    void dispatch_photon_message(PeerState& peer, const uint8_t* payload, size_t len, uint8_t channel, bool wasReliable) {
        if (!payload || len < 2) return;

        // InitV3 (0xF5) ou Init padrão (0xF3 0x00)
        if (payload[0] == 0xF5 || (payload[0] == 0xF3 && payload[1] == kMsgInit)) {
            InitInfo init;
            if (parse_init_message(payload, len, init)) {
                peer.protoVer    = init.version;
                peer.initialized = true;
                if (!init.appId.empty()) peer.appId = init.appId;
                send_photon_payload(peer, build_init_response(), channel, true);
            }
            return;
        }

        if (payload[0] != 0xF3) return;
        const bool isEncrypted = (payload[1] & 0x80u) != 0;
        const uint8_t msgType  = payload[1] & 0x7Fu;

        const uint8_t* bodyPtr = payload + 2;
        size_t         bodyLen = len - 2;
        std::vector<uint8_t> decrypted;

        if (isEncrypted) {
            if (!peer.crypto.decrypt(bodyPtr, bodyLen, decrypted)) {
                Logger::instance().warn("Photon", "Failed decrypting encrypted Photon payload from peerId=" + std::to_string(peer.peerId));
                return;
            }
            bodyPtr = decrypted.data();
            bodyLen = decrypted.size();
        }

        if (msgType == kMsgInternalOpRequest) {
            OperationRequest req;
            if (deserialize_operation_request(peer.protoVer, bodyPtr, bodyLen, req)) {
                handle_internal_op(peer, req);
            }
            return;
        }

        if (msgType == kMsgOperation) {
            OperationRequest req;
            if (!deserialize_operation_request(peer.protoVer, bodyPtr, bodyLen, req)) {
                Logger::instance().warn("Photon", "Failed deserializing OperationRequest (proto=" +
                                                  std::to_string(static_cast<int>(peer.protoVer)) + ", bytes=" + std::to_string(bodyLen) + ")");
                return;
            }
            if (peer.role == ServerRole::NameServer) {
                handle_name_server_op(peer, req, isEncrypted);
            } else if (peer.role == ServerRole::MasterServer) {
                handle_master_server_op(peer, req, isEncrypted);
            } else {
                handle_game_server_op(peer, req, channel, isEncrypted, wasReliable);
            }
        }
    }

    void process_datagram(ServerRole role, SOCKET sock, const sockaddr_in& from, const uint8_t* buf, size_t len) {
        ++packetsIn;
        if (!source_allowed(from)) {
            ++refusedDatagrams;
            return;
        }

        const uint64_t epKey = endpoint_key(from);
        auto& peerMap = peers_for(role);

        // Eco instantâneo (0ms) para as sondas UDP do RegionPinger do PhotonRealtime (16 bytes começando com 0x7D*4).
        // Só ecoa sondas pequenas, e para origens desconhecidas só dentro do limite por segundo (sem virar refletor).
        if (len >= 8 && buf[0] == 0x7D && buf[1] == 0x7D && buf[2] == 0x7D && buf[3] == 0x7D) {
            const bool known = peerMap.find(epKey) != peerMap.end();
            if (len > 64 || (!known && !take_echo_token())) {
                ++refusedDatagrams;
                return;
            }
            sendto(sock, reinterpret_cast<const char*>(buf), static_cast<int>(len), 0,
                   reinterpret_cast<const sockaddr*>(&from), sizeof(from));
            ++packetsOut;
            return;
        }

        if (len < 12) return;
        const uint16_t hdrPeerId   = rd_be16(buf + 0);
        const uint8_t  hdrFlags    = buf[2];
        const uint8_t  cmdCount    = buf[3];
        const uint32_t clientTime  = rd_be32(buf + 4);
        const uint32_t hdrChall    = rd_be32(buf + 8);

        PeerState* peer = nullptr;
        if (auto it = peerMap.find(epKey); it != peerMap.end()) {
            peer = it->second.get();
        } else {
            // Só cria estado para quem está realmente abrindo conexão (comando Connect no datagrama) e dentro do limite
            bool hasConnect = false;
            for (size_t p = 12, ci = 0; ci < cmdCount && p + 12 <= len; ++ci) {
                const uint32_t cl = rd_be32(buf + p + 4);
                if (cl < 12 || p + cl > len) break;
                if (buf[p] == kCmdConnect) {
                    hasConnect = true;
                    break;
                }
                p += cl;
            }
            if (!hasConnect || peerMap.size() >= peer_limit()) {
                ++refusedDatagrams;
                return;
            }
            auto np = std::make_unique<PeerState>();
            np->fragBudget = &fragmentBytesInUse;
            np->role       = role;
            np->sock       = sock;
            np->remoteAddr = from;
            np->epKey      = epKey;
            np->peerId     = (hdrPeerId != 0xFFFF && hdrPeerId != 0xFFFE) ? hdrPeerId : (++nextPeerId);
            if (np->peerId == 0 || np->peerId >= 0xFFFE) np->peerId = 1;
            np->challenge  = (hdrFlags == 0xCC) ? 0x12345678u : hdrChall;
            np->useCrc     = (hdrFlags == 0xCC);
            peer           = np.get();
            peerMap[epKey] = std::move(np);
        }

        peer->lastRecvTick = GetTickCount64();
        if (hdrFlags == 0xCC) peer->useCrc = true;
        else if (hdrFlags == 0x00 && hdrChall != 0 && !peer->connected) peer->challenge = hdrChall;

        size_t pos = 12;
        for (uint8_t ci = 0; ci < cmdCount && pos + 12 <= len; ++ci) {
            const uint8_t  cmdType  = buf[pos + 0];
            const uint8_t  chanId   = buf[pos + 1];
            const uint8_t  cmdFlags = buf[pos + 2];
            const uint32_t cmdLen   = rd_be32(buf + pos + 4);
            const uint32_t relSeq   = rd_be32(buf + pos + 8);
            if (cmdLen < 12 || pos + cmdLen > len) break;

            const uint8_t* cmdPtr = buf + pos;
            pos += cmdLen;

            const bool isReliable = (cmdFlags & 1u) != 0 ||
                                    cmdType == kCmdConnect || cmdType == kCmdPing ||
                                    cmdType == kCmdSendReliable || cmdType == kCmdSendFragment ||
                                    cmdType == kCmdSendReliableUnsequenced || cmdType == kCmdSendFragmentUnsequenced;
            const bool isUnseqAck = (cmdType == kCmdSendReliableUnsequenced || cmdType == kCmdSendFragmentUnsequenced);

            switch (cmdType) {
                case kCmdAck:
                case kCmdAckUnsequenced: {
                    if (cmdLen >= 20) {
                        const uint32_t ackedSeq = rd_be32(cmdPtr + 12);
                        peer->resendQueue.erase(
                            std::remove_if(peer->resendQueue.begin(), peer->resendQueue.end(),
                                           [&](const PendingReliable& pr) {
                                               return pr.channel == chanId && pr.reliableSeq == ackedSeq;
                                           }),
                            peer->resendQueue.end());
                    }
                    break;
                }
                case kCmdConnect: {
                    // Connect de uma sessão que já trocou dados = o jogo reiniciou saindo pela mesma porta. Continuar
                    // a sessão velha descartava as sequências novas como "repetidas" e o jogo ficava preso conectando:
                    // começa do zero (e o ator velho sai da sala). Connect repetido antes de qualquer dado (o
                    // VerifyConnect se perdeu) só reenvia a confirmação, como antes.
                    bool jaTrocouDados = peer->initialized;
                    for (const auto& [ch, seen] : peer->seenReliableSeq) {
                        if (ch != kControlChannel && !seen.empty()) jaTrocouDados = true;
                    }
                    if (peer->connected && jaTrocouDados) {
                        if (role == ServerRole::GameServer) remove_peer_from_room(*peer);
                        auto np = std::make_unique<PeerState>();
                        np->fragBudget = &fragmentBytesInUse;
                        np->role       = role;
                        np->sock       = sock;
                        np->remoteAddr = from;
                        np->epKey      = epKey;
                        np->peerId     = ++nextPeerId;
                        if (np->peerId == 0 || np->peerId >= 0xFFFE) np->peerId = 1;
                        np->challenge  = (hdrFlags == 0xCC) ? 0x12345678u : hdrChall;
                        np->useCrc     = (hdrFlags == 0xCC);
                        np->lastRecvTick = GetTickCount64();
                        peerMap[epKey] = std::move(np);
                        peer = peerMap[epKey].get();
                    }
                    if (peer->peerId == 0 || peer->peerId >= 0xFFFE) {
                        peer->peerId = ++nextPeerId;
                        if (peer->peerId == 0 || peer->peerId >= 0xFFFE) peer->peerId = 1;
                    }
                    peer->connected = true;
                    send_ack(*peer, chanId, relSeq, clientTime);
                    send_verify_connect(*peer);
                    break;
                }
                case kCmdPing: {
                    send_ack(*peer, chanId, relSeq, clientTime);
                    break;
                }
                case kCmdDisconnect: {
                    if (role == ServerRole::GameServer) remove_peer_from_room(*peer);
                    peerMap.erase(epKey);
                    return;  // Peer destruído
                }
                case kCmdSendReliable:
                case kCmdSendReliableUnsequenced: {
                    send_ack(*peer, chanId, relSeq, clientTime, isUnseqAck);
                    auto& seen = peer->seenReliableSeq[chanId];
                    if (!seen.insert(relSeq).second) break;  // Retransmissão duplicada
                    while (seen.size() > 2048) seen.erase(seen.begin());  // cabe uma mensagem de 512 fragmentos
                    if (cmdType == kCmdSendReliable) {
                        deliver_reliable_in_order(*peer, cmdType, chanId, relSeq, cmdPtr, cmdLen);
                    } else {
                        dispatch_photon_message(*peer, cmdPtr + 12, cmdLen - 12, chanId, true);
                    }
                    break;
                }
                case kCmdSendUnreliable:
                case kCmdSendUnsequenced: {
                    if (cmdLen > 16) {
                        dispatch_photon_message(*peer, cmdPtr + 16, cmdLen - 16, chanId, false);
                    }
                    break;
                }
                case kCmdSendFragment:
                case kCmdSendFragmentUnsequenced: {
                    send_ack(*peer, chanId, relSeq, clientTime, isUnseqAck);
                    if (cmdLen < 32 || !peer->connected) break;  // Fragmento só de peer já conectado
                    {
                        // Fragmento reenviado (o ACK se perdeu) depois da mensagem já montada: antes abria uma
                        // remontagem nova e a mensagem inteira era executada de novo
                        auto& seenF = peer->seenReliableSeq[chanId];
                        if (!seenF.insert(relSeq).second) break;
                        while (seenF.size() > 2048) seenF.erase(seenF.begin());
                    }
                    if (cmdType == kCmdSendFragment) {
                        deliver_reliable_in_order(*peer, cmdType, chanId, relSeq, cmdPtr, cmdLen);
                    } else {
                        process_fragment_cmd(*peer, chanId, cmdPtr, cmdLen);
                    }
                    break;
                }
                default: {
                    if (isReliable) send_ack(*peer, chanId, relSeq, clientTime);
                    break;
                }
            }
        }
    }

    void accept_tcp_clients(ServerRole role, SOCKET listenSock) {
        if (listenSock == INVALID_SOCKET) return;
        for (int tries = 0; tries < 16; ++tries) {
            sockaddr_in cliAddr{};
            int addrLen = sizeof(cliAddr);
            SOCKET c = accept(listenSock, reinterpret_cast<sockaddr*>(&cliAddr), &addrLen);
            if (c == INVALID_SOCKET) break;
            if (!source_allowed(cliAddr) || peers_for(role).size() >= peer_limit()) {
                ++refusedDatagrams;
                closesocket(c);
                continue;
            }

            net::set_nonblocking(c);
            net::set_tcp_nodelay(c);

            const uint64_t epKey = (1ULL << 48) | endpoint_key(cliAddr);
            auto np = std::make_unique<PeerState>();
            np->role         = role;
            np->sock         = c;
            np->isTcp        = true;
            np->remoteAddr   = cliAddr;
            np->epKey        = epKey;
            np->peerId       = ++nextPeerId;
            if (np->peerId == 0 || np->peerId >= 0xFFFE) np->peerId = 1;
            np->connected    = true;
            np->lastRecvTick = GetTickCount64();
            peers_for(role)[epKey] = std::move(np);
        }
    }

    // Retorna false se a conexão TCP fechou ou deu erro e deve ser removida
    bool process_tcp_peer_read(PeerState& peer) {
        uint8_t tmp[8192];
        for (int iter = 0; iter < 16; ++iter) {
            const int n = recv(peer.sock, reinterpret_cast<char*>(tmp), sizeof(tmp), 0);
            if (n > 0) {
                ++packetsIn;
                peer.lastRecvTick = GetTickCount64();
                peer.tcpRxBuf.insert(peer.tcpRxBuf.end(), tmp, tmp + n);
                if (peer.tcpRxBuf.size() > 4 * 1024 * 1024) return false;
            } else if (n == 0) {
                return false;  // Fechamento remoto normal
            } else {
                const int werr = WSAGetLastError();
                if (werr == WSAEWOULDBLOCK) break;
                return false;
            }
        }

        // Parse do enquadramento TCP do TPeer do Photon (conferido em SocketTcp.ReceiveLoop do Photon3Unity3D.dll):
        //  - 0xF0 + 4B clientTime => 9B pong [0xF0, BE32(serverTime), clientTime[0..3]]
        //  - 0xFB + BE32(totalLen) + chan + flag + payload[totalLen-7]
        // Os quadros são consumidos por um índice e o buffer é encurtado uma vez só no fim (apagar do começo a cada
        // quadro custava tempo quadrático numa rajada); as respostas saem juntas num único send()
        size_t pos = 0;
        bool ok = true;
        peer.tcpBatching = true;
        while (pos < peer.tcpRxBuf.size()) {
            const uint8_t* cur  = peer.tcpRxBuf.data() + pos;
            const size_t   left = peer.tcpRxBuf.size() - pos;
            const uint8_t  tag  = cur[0];
            if (tag == 0xF0) {
                if (left < 5) break;
                uint8_t pong[9]{};
                pong[0] = 0xF0;
                wr_be32(pong + 1, now_ms32());
                std::memcpy(pong + 5, cur + 1, 4);
                pos += 5;
                queue_tcp_bytes(peer, pong, sizeof(pong));
            } else if (tag == 0xFB) {
                if (left < 7) break;
                const uint32_t totalLen = rd_be32(cur + 1);
                if (totalLen < 7 || totalLen > 4 * 1024 * 1024) {
                    ok = false;
                    break;
                }
                if (left < totalLen) break;
                const uint8_t chan     = cur[5];
                const bool    reliable = (cur[6] == 0);
                std::vector<uint8_t> payload(cur + 7, cur + totalLen);
                pos += totalLen;
                dispatch_photon_message(peer, payload.data(), payload.size(), chan, reliable);
            } else {
                ok = false;  // Magic de enquadramento TCP desconhecido
                break;
            }
        }
        peer.tcpBatching = false;
        if (pos > 0) peer.tcpRxBuf.erase(peer.tcpRxBuf.begin(), peer.tcpRxBuf.begin() + static_cast<ptrdiff_t>(pos));
        flush_tcp_tx(peer);
        return ok && !peer.tcpOverflow;
    }

    void close_all_tcp_peers(std::unordered_map<uint64_t, std::unique_ptr<PeerState>>& pm) {
        for (auto& [k, p] : pm) {
            if (p && p->isTcp && p->sock != INVALID_SOCKET) {
                closesocket(p->sock);
                p->sock = INVALID_SOCKET;
            }
        }
    }

    void maintenance_tick() {
        const uint64_t now = GetTickCount64();
        auto maintain_map = [&](std::unordered_map<uint64_t, std::unique_ptr<PeerState>>& pm, bool isGame) {
            std::vector<uint64_t> staleKeys;
            for (auto& [k, peer] : pm) {
                if (!peer) { staleKeys.push_back(k); continue; }
                if (peer->isTcp) {
                    if (!peer->tcpTxBuf.empty()) flush_tcp_tx(*peer);
                    if (peer->tcpOverflow || now - peer->lastRecvTick > 60000) staleKeys.push_back(k);
                    continue;
                }
                // Reenvia comandos UDP confiáveis sem ACK com intervalo crescente (220 ms até 1 s). Jogar o comando fora
                // deixava o cliente esperando aquela sequência para sempre (jogo congelado sem cair); se passar de
                // kReliableGiveUpMs sem ACK, o par é desligado como o Photon faz no DisconnectTimeout.
                bool desistiu = false;
                for (auto& pr : peer->resendQueue) {
                    if (pr.firstSentTick == 0) pr.firstSentTick = pr.lastSentTick;
                    if (now - pr.firstSentTick > kReliableGiveUpMs) {
                        desistiu = true;
                        break;
                    }
                    const uint64_t intervalo = std::min<uint64_t>(220 + 80 * static_cast<uint64_t>(pr.retries), 1000);
                    if (now - pr.lastSentTick >= intervalo) {
                        send_raw_datagram(*peer, pr.commandBytes, 1);
                        pr.lastSentTick = now;
                        ++pr.retries;
                    }
                }
                if (desistiu) {
                    Logger::instance().warn("Photon", "Cliente sem confirmar pacotes há " +
                                                          std::to_string(kReliableGiveUpMs / 1000) + " s: desligado");
                    staleKeys.push_back(k);
                    continue;
                }
                // Buraco na sequência que o reenvio não fechou em 1,5 s: executa o que estava esperando, em ordem
                std::vector<uint8_t> canaisPresos;
                for (const auto& [ch, since] : peer->heldSinceTick) {
                    if (now - since >= 1500) canaisPresos.push_back(ch);
                }
                for (uint8_t ch : canaisPresos) flush_held_reliable(*peer, ch);
                // Descarta montagens de fragmentos incompletas com mais de 15s (evita vazamento quando rajadas UDP se perdem)
                for (auto fit = peer->fragments.begin(); fit != peer->fragments.end(); ) {
                    if (now - fit->second.createdTick > 15000) {
                        peer->release_fragment(fit->second);
                        fit = peer->fragments.erase(fit);
                    } else {
                        ++fit;
                    }
                }
                // Descarta peers UDP que estouraram o tempo (30s em silêncio)
                if (now - peer->lastRecvTick > 30000) {
                    staleKeys.push_back(k);
                }
            }
            for (uint64_t sk : staleKeys) {
                if (auto it = pm.find(sk); it != pm.end()) {
                    if (isGame && it->second) remove_peer_from_room(*it->second);
                    if (it->second && it->second->isTcp && it->second->sock != INVALID_SOCKET) {
                        closesocket(it->second->sock);
                        it->second->sock = INVALID_SOCKET;
                    }
                    pm.erase(it);
                }
            }
        };

        maintain_map(namePeers, false);
        maintain_map(masterPeers, false);
        maintain_map(gamePeers, true);

        // Jogador inativo cujo PlayerTTL acabou sai de vez, como no Photon: Leave definitivo (sem IsInactive) para os
        // outros apagarem o personagem dele. Antes ficava inativo para sempre. PlayerTTL negativo = espera sem fim.
        for (auto& [rk, roomPtr] : rooms) {
            if (!roomPtr || roomPtr->playerTtl <= 0) continue;
            PhotonRoom& room = *roomPtr;
            std::vector<int32_t> expirados;
            for (const auto& [nr, actor] : room.actors) {
                if (actor.inactive && actor.inactiveSinceTick != 0 &&
                    now - actor.inactiveSinceTick >= static_cast<uint64_t>(room.playerTtl)) {
                    expirados.push_back(nr);
                }
            }
            for (int32_t nr : expirados) {
                room.actors.erase(nr);
                if (room.cleanupCacheOnLeave) {
                    room.eventCache.erase(
                        std::remove_if(room.eventCache.begin(), room.eventCache.end(),
                                       [&](const CachedEvent& ce) { return !ce.isGlobal && ce.senderActorNr == nr; }),
                        room.eventCache.end());
                    room.recount_cache_bytes();
                }
                const auto remaining = room.active_actor_list();
                if (remaining.empty()) continue;
                EventData ev;
                ev.code = kEvLeave;
                ev.params[kParamActorNr]        = PhotonValue::make_i32(nr);
                ev.params[kParamActorList]      = PhotonValue::make_i32_array(remaining);
                ev.params[kParamMasterClientId] = PhotonValue::make_i32(room.masterClientId);
                broadcast_room_event(room, ev, nr, 0, true);
            }
        }

        // Expira salas vazias cujo emptyRoomTtl já passou (evita kErrGameAlreadyExists 32766 ao recriar a sala!)
        for (auto rit = rooms.begin(); rit != rooms.end(); ) {
            if (!rit->second) {
                rit = rooms.erase(rit);
                continue;
            }
            const PhotonRoom& room = *rit->second;
            if (room.active_actor_list().empty()) {
                const uint64_t ttlMs = static_cast<uint64_t>(std::max<int32_t>(room.emptyRoomTtl, 5000));
                if (now - room.lastActivityTick >= ttlMs) {
                    rit = rooms.erase(rit);
                    continue;
                }
            }
            ++rit;
        }

        // Descarta tokens de autenticação com mais de 1 hora quando o cache passa de 256 entradas
        if (tokens.size() > 256) {
            for (auto tit = tokens.begin(); tit != tokens.end(); ) {
                if (now - tit->second.createdTick > 3600000ULL) tit = tokens.erase(tit);
                else ++tit;
            }
        }
    }
};

namespace {

SOCKET bind_udp_socket(const std::string& bindIp, uint16_t port, std::string* outErr) {
    // Com SO_REUSEADDR o bind "dava certo" mesmo com outro programa já na porta, e os jogos (que falam com
    // 127.0.0.1) acabavam conversando com ele. Antes confere, sem reuso, se a porta está livre no 127.0.0.1 (ocupada
    // ali ou no curinga = de outro programa). O reuso continua para conviver com os proxies do DirectNet, que usam a
    // mesma porta em outros endereços de loopback (127.10.0.x).
    {
        net::UdpBindOptions probeOpt;
        int probeErr = 0;
        SOCKET probe = net::bind_udp_v4("127.0.0.1", port, probeOpt, nullptr, &probeErr);
        if (probe == INVALID_SOCKET && probeErr == WSAEADDRINUSE) {
            if (outErr) {
                *outErr = "Não foi possível abrir a porta UDP " + std::to_string(port) +
                          " do servidor Photon local: outro programa já está usando essa porta. Feche o outro "
                          "programa ou jogo que está usando essa porta e tente de novo.";
            }
            return INVALID_SOCKET;
        }
        if (probe != INVALID_SOCKET) closesocket(probe);
    }
    net::UdpBindOptions opt;
    opt.reuseAddr = true;
    int werr = 0;
    SOCKET s = net::bind_udp_v4(bindIp, port, opt, nullptr, &werr);
    if (s == INVALID_SOCKET && outErr) {
        *outErr = "Não foi possível abrir a porta UDP " + std::to_string(port) +
                  " do servidor Photon local (erro WSA " + std::to_string(werr) +
                  "). Feche o outro programa ou jogo que está usando essa porta e tente de novo.";
    }
    return s;
}

SOCKET bind_tcp_listen_socket(const std::string& bindIp, uint16_t port) {
    if (port == 0) return INVALID_SOCKET;
    return net::bind_tcp_listener_v4(bindIp, port, SOMAXCONN);
}

}  // namespace

PhotonLocalServer::PhotonLocalServer() = default;

PhotonLocalServer::~PhotonLocalServer() {
    stop();
}

bool PhotonLocalServer::start(const PhotonServerConfig& cfg, std::string* outErr) {
    if (running_.load()) return true;
    stop();

    cfg_ = cfg;
    impl_ = new Impl();
    impl_->cfg = cfg;

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        if (outErr) *outErr = "Não foi possível iniciar a rede do Windows para o servidor Photon local (WSAStartup falhou).";
        delete impl_;
        impl_ = nullptr;
        return false;
    }
    impl_->wsaStarted = true;

    // Loopback só quando pedido; Auto/AllInterfaces escutam em 0.0.0.0 (o Auto filtra as origens públicas)
    const std::string bindIp = (cfg_.bindScope == PhotonBindScope::LoopbackOnly) ? "127.0.0.1" : "0.0.0.0";

    impl_->nameSock   = bind_udp_socket(bindIp, cfg_.nameServerPort, outErr);
    impl_->masterSock = (impl_->nameSock != INVALID_SOCKET) ? bind_udp_socket(bindIp, cfg_.masterServerPort, outErr) : INVALID_SOCKET;
    impl_->gameSock   = (impl_->masterSock != INVALID_SOCKET) ? bind_udp_socket(bindIp, cfg_.gameServerPort, outErr) : INVALID_SOCKET;

    if (impl_->nameSock == INVALID_SOCKET || impl_->masterSock == INVALID_SOCKET || impl_->gameSock == INVALID_SOCKET) {
        if (impl_->nameSock != INVALID_SOCKET) closesocket(impl_->nameSock);
        if (impl_->masterSock != INVALID_SOCKET) closesocket(impl_->masterSock);
        if (impl_->gameSock != INVALID_SOCKET) closesocket(impl_->gameSock);
        WSACleanup();
        delete impl_;
        impl_ = nullptr;
        return false;
    }

    // Tenta fazer bind das UseAlternativeUdpPorts do Photon (27000/27001/27002) se estiverem ativadas e livres
    if (cfg_.bindAltUdpPorts && cfg_.nameServerPort == 5058) {
        std::string altErr;
        impl_->altNameSock   = bind_udp_socket(bindIp, 27000, &altErr);
        impl_->altMasterSock = bind_udp_socket(bindIp, 27001, &altErr);
        impl_->altGameSock   = bind_udp_socket(bindIp, 27002, &altErr);
    }

    // Tenta fazer bind das portas de transporte TCP do Photon (4533 Name / 4530 Master / 4531 Game)
    if (cfg_.enableTcp) {
        impl_->tcpNameListen   = bind_tcp_listen_socket(bindIp, cfg_.tcpNamePort);
        impl_->tcpMasterListen = bind_tcp_listen_socket(bindIp, cfg_.tcpMasterPort);
        impl_->tcpGameListen   = bind_tcp_listen_socket(bindIp, cfg_.tcpGamePort);
    }

    stopReq_.store(false);
    running_.store(true);
    {
        std::lock_guard<std::mutex> lock(statsMu_);
        stats_            = PhotonServerStats{};
        stats_.running    = true;
        stats_.namePort   = cfg_.nameServerPort;
        stats_.masterPort = cfg_.masterServerPort;
        stats_.gamePort   = cfg_.gameServerPort;
        stats_.bindAddress = bindIp;
    }

    Logger::instance().info(
        "Photon",
        std::string("Embedded Photon Realtime/PUN2/Voice server started (") +
            (cfg_.bindScope == PhotonBindScope::Auto ? "auto: LAN/VPN only" :
             cfg_.bindScope == PhotonBindScope::LoopbackOnly ? "loopback only" : "all interfaces") +
            ") on UDP " + bindIp + ":" +
            std::to_string(cfg_.nameServerPort) + "/" +
            std::to_string(cfg_.masterServerPort) + "/" +
            std::to_string(cfg_.gameServerPort) +
            (impl_->altNameSock != INVALID_SOCKET ? " + AltUDP 27000/27001/27002" : "") +
            (impl_->tcpNameListen != INVALID_SOCKET
                 ? (" + TCP " + std::to_string(cfg_.tcpNamePort) + "/" +
                    std::to_string(cfg_.tcpMasterPort) + "/" + std::to_string(cfg_.tcpGamePort))
                 : "") + ".");

    worker_ = std::thread(&PhotonLocalServer::server_loop, this);
    return true;
}

void PhotonLocalServer::stop() {
    stopReq_.store(true);
    if (worker_.joinable()) {
        worker_.join();
    }
    running_.store(false);
    if (impl_) {
        impl_->close_all_tcp_peers(impl_->namePeers);
        impl_->close_all_tcp_peers(impl_->masterPeers);
        impl_->close_all_tcp_peers(impl_->gamePeers);

        auto close_if = [](SOCKET& s) {
            if (s != INVALID_SOCKET) {
                closesocket(s);
                s = INVALID_SOCKET;
            }
        };
        close_if(impl_->nameSock);
        close_if(impl_->masterSock);
        close_if(impl_->gameSock);
        close_if(impl_->altNameSock);
        close_if(impl_->altMasterSock);
        close_if(impl_->altGameSock);
        close_if(impl_->tcpNameListen);
        close_if(impl_->tcpMasterListen);
        close_if(impl_->tcpGameListen);
        if (impl_->wsaStarted) WSACleanup();
        delete impl_;
        impl_ = nullptr;
        Logger::instance().info("Photon", "Embedded Photon server stopped cleanly.");
    }
    std::lock_guard<std::mutex> lock(statsMu_);
    stats_.running = false;
}

PhotonServerStats PhotonLocalServer::get_stats() const {
    std::lock_guard<std::mutex> lock(statsMu_);
    return stats_;
}

// Uma exceção (ex.: std::bad_alloc) numa thread sem catch chama std::terminate e fecha o SplitForge
// inteiro; aqui ela vira um erro no log e o servidor volta a atender.
void PhotonLocalServer::server_loop() {
    while (!stopReq_.load(std::memory_order_relaxed)) {
        try {
            server_loop_body();
            return;
        } catch (const std::exception& e) {
            Logger::instance().error("Photon", std::string("Erro inesperado na thread do servidor: ") + e.what());
        } catch (...) {
            Logger::instance().error("Photon", "Erro inesperado na thread do servidor");
        }
        Sleep(50);
    }
}

void PhotonLocalServer::server_loop_body() {
    std::vector<uint8_t> rxBuf(65536);
    uint64_t lastMaint = GetTickCount64();

    struct SockSlot {
        ServerRole role;
        SOCKET     sock;
    };
    std::vector<SockSlot> udpSlots;
    udpSlots.reserve(6);
    udpSlots.push_back({ServerRole::NameServer,   impl_->nameSock});
    udpSlots.push_back({ServerRole::MasterServer, impl_->masterSock});
    udpSlots.push_back({ServerRole::GameServer,   impl_->gameSock});
    if (impl_->altNameSock   != INVALID_SOCKET) udpSlots.push_back({ServerRole::NameServer,   impl_->altNameSock});
    if (impl_->altMasterSock != INVALID_SOCKET) udpSlots.push_back({ServerRole::MasterServer, impl_->altMasterSock});
    if (impl_->altGameSock   != INVALID_SOCKET) udpSlots.push_back({ServerRole::GameServer,   impl_->altGameSock});

    std::vector<SockSlot> tcpListeners;
    if (impl_->tcpNameListen   != INVALID_SOCKET) tcpListeners.push_back({ServerRole::NameServer,   impl_->tcpNameListen});
    if (impl_->tcpMasterListen != INVALID_SOCKET) tcpListeners.push_back({ServerRole::MasterServer, impl_->tcpMasterListen});
    if (impl_->tcpGameListen   != INVALID_SOCKET) tcpListeners.push_back({ServerRole::GameServer,   impl_->tcpGameListen});

    while (!stopReq_.load(std::memory_order_relaxed)) {
        fd_set rfds;
        fd_set wfds;
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        bool hasWfds = false;

        for (const auto& s : udpSlots) FD_SET(s.sock, &rfds);
        for (const auto& l : tcpListeners) FD_SET(l.sock, &rfds);

        auto add_tcp_peers = [&](auto& pm) {
            for (const auto& [k, p] : pm) {
                if (p && p->isTcp && p->sock != INVALID_SOCKET) {
                    FD_SET(p->sock, &rfds);
                    if (!p->tcpTxBuf.empty()) {
                        FD_SET(p->sock, &wfds);
                        hasWfds = true;
                    }
                }
            }
        };
        add_tcp_peers(impl_->namePeers);
        add_tcp_peers(impl_->masterPeers);
        add_tcp_peers(impl_->gamePeers);

        // Dorme pouco só quando há retransmissão pendente; sem peers dorme 500 ms (antes acordava 50x/s sempre)
        bool anyPeers = false;
        bool anyResend = false;
        for (auto* pm : {&impl_->namePeers, &impl_->masterPeers, &impl_->gamePeers}) {
            if (!pm->empty()) anyPeers = true;
            for (const auto& [k, p] : *pm) {
                if (p && !p->resendQueue.empty()) {
                    anyResend = true;
                    break;
                }
            }
            if (anyResend) break;
        }
        const long waitMs = anyResend ? 20 : (anyPeers ? 100 : (impl_->rooms.empty() ? 500 : 250));
        timeval tv{};
        tv.tv_sec  = 0;
        tv.tv_usec = waitMs * 1000;

        const int ready = select(0, &rfds, hasWfds ? &wfds : nullptr, nullptr, &tv);
        if (ready > 0) {
            // 1. Datagramas UDP
            for (const auto& s : udpSlots) {
                if (!FD_ISSET(s.sock, &rfds)) continue;
                for (int burst = 0; burst < 64; ++burst) {
                    sockaddr_in from{};
                    int fromLen = sizeof(from);
                    const int n = recvfrom(
                        s.sock, reinterpret_cast<char*>(rxBuf.data()), static_cast<int>(rxBuf.size()), 0,
                        reinterpret_cast<sockaddr*>(&from), &fromLen);
                    if (n <= 0) break;
                    impl_->process_datagram(s.role, s.sock, from, rxBuf.data(), static_cast<size_t>(n));
                }
            }

            // 2. Aceita conexões TCP de entrada
            for (const auto& l : tcpListeners) {
                if (FD_ISSET(l.sock, &rfds)) {
                    impl_->accept_tcp_clients(l.role, l.sock);
                }
            }

            // 3. Processa peers TCP prontos para leitura/escrita
            auto pump_tcp_peers = [&](auto& pm, bool isGame) {
                std::vector<uint64_t> keys;
                keys.reserve(pm.size());
                for (const auto& [k, p] : pm) {
                    if (p && p->isTcp && p->sock != INVALID_SOCKET) keys.push_back(k);
                }
                for (uint64_t k : keys) {
                    auto it = pm.find(k);
                    if (it == pm.end() || !it->second || !it->second->isTcp) continue;
                    PeerState& peer = *it->second;
                    if (hasWfds && FD_ISSET(peer.sock, &wfds)) {
                        impl_->flush_tcp_tx(peer);
                    }
                    if (FD_ISSET(peer.sock, &rfds)) {
                        if (!impl_->process_tcp_peer_read(peer)) {
                            if (isGame) impl_->remove_peer_from_room(peer);
                            closesocket(peer.sock);
                            peer.sock = INVALID_SOCKET;
                            pm.erase(it);
                        }
                    }
                }
            };
            pump_tcp_peers(impl_->namePeers, false);
            pump_tcp_peers(impl_->masterPeers, false);
            pump_tcp_peers(impl_->gamePeers, true);
        }

        const uint64_t now = GetTickCount64();
        if (now - lastMaint >= 100) {
            lastMaint = now;
            impl_->maintenance_tick();
            std::lock_guard<std::mutex> lock(statsMu_);
            stats_.running        = true;
            stats_.connectedPeers = static_cast<uint32_t>(
                impl_->namePeers.size() + impl_->masterPeers.size() + impl_->gamePeers.size());
            stats_.activeRooms    = static_cast<uint32_t>(impl_->rooms.size());
            stats_.authAccepted   = impl_->authAccepted;
            stats_.eventsRelayed  = impl_->eventsRelayed;
            stats_.packetsIn      = impl_->packetsIn;
            stats_.packetsOut     = impl_->packetsOut;
            stats_.fragmentBytesInUse = impl_->fragmentBytesInUse;
            stats_.refusedDatagrams   = impl_->refusedDatagrams;
            stats_.tcpTxBacklogPeak   = impl_->tcpTxBacklogPeak;
            stats_.authTokensCached   = impl_->tokens.size();
            {
                uint64_t cacheBytes = 0;
                for (const auto& [rk, rp] : impl_->rooms) {
                    if (!rp) continue;
                    cacheBytes += rp->eventCacheBytes;
                }
                stats_.eventCacheBytes = cacheBytes;
            }
        }
    }
}

}  // namespace sf::photon
