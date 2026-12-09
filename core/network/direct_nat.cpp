#include "core/network/direct_nat.hpp"

#include "core/diagnostics/logger.hpp"
#include "core/network/net_util.hpp"
#include "shared/utf8_util.hpp"

#include <bcrypt.h>
#include <iphlpapi.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <vector>

namespace sf {

namespace {

constexpr uint32_t kStunMagicCookie = 0x2112A442u;

std::string trim_ws(std::string s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.pop_back();
    return s;
}

bool parse_ipv4_octets(const std::string& ip, uint8_t out[4]) {
    unsigned a = 0, b = 0, c = 0, d = 0;
    int n = 0;
    if (std::sscanf(ip.c_str(), "%u.%u.%u.%u%n", &a, &b, &c, &d, &n) != 4) return false;
    if (n != static_cast<int>(ip.size())) return false;
    if (a > 255 || b > 255 || c > 255 || d > 255) return false;
    out[0] = static_cast<uint8_t>(a);
    out[1] = static_cast<uint8_t>(b);
    out[2] = static_cast<uint8_t>(c);
    out[3] = static_cast<uint8_t>(d);
    return true;
}

using net::rd16;
using net::rd32;
using net::wr16;
using net::wr32;

bool parse_stun_response(const uint8_t* buf, int len, const uint8_t txId[12],
                         int expectFamily, std::string& outIp, uint16_t& outPort) {
    if (len < 20) return false;
    const uint16_t msgType = rd16(buf);
    const uint16_t msgLen  = rd16(buf + 2);
    const uint32_t cookie  = rd32(buf + 4);
    if (msgType != 0x0101u || cookie != kStunMagicCookie) return false;
    if (std::memcmp(buf + 8, txId, 12) != 0) return false;

    const int end = std::min(len, 20 + static_cast<int>(msgLen));
    int pos = 20;
    while (pos + 4 <= end) {
        const uint16_t aType = rd16(buf + pos);
        const uint16_t aLen  = rd16(buf + pos + 2);
        pos += 4;
        if (pos + aLen > end) break;
        const uint8_t* val = buf + pos;

        if ((aType == 0x0020u || aType == 0x0001u) && aLen >= 8) {
            const uint8_t fam = val[1];
            const bool isXor = (aType == 0x0020u);
            if (fam == 0x01u && expectFamily == AF_INET) {
                uint16_t port = rd16(val + 2);
                uint32_t ip   = rd32(val + 4);
                if (isXor) {
                    port ^= static_cast<uint16_t>(kStunMagicCookie >> 16);
                    ip   ^= kStunMagicCookie;
                }
                in_addr in{};
                in.s_addr = htonl(ip);
                char ipStr[INET_ADDRSTRLEN]{};
                if (inet_ntop(AF_INET, &in, ipStr, sizeof(ipStr))) {
                    outIp   = ipStr;
                    outPort = port;
                    return true;
                }
            } else if (fam == 0x02u && expectFamily == AF_INET6 && aLen >= 20) {
                uint16_t port = rd16(val + 2);
                uint8_t addrBytes[16]{};
                std::memcpy(addrBytes, val + 4, 16);
                if (isXor) {
                    port ^= static_cast<uint16_t>(kStunMagicCookie >> 16);
                    for (int i = 0; i < 16; ++i) {
                        addrBytes[i] ^= buf[4 + i];  // cookie (4B) + ID da transação (12B)
                    }
                }
                in6_addr in6{};
                std::memcpy(&in6, addrBytes, 16);
                char ipStr[INET6_ADDRSTRLEN]{};
                if (inet_ntop(AF_INET6, &in6, ipStr, sizeof(ipStr))) {
                    outIp   = ipStr;
                    outPort = port;
                    return true;
                }
            }
        }
        pos += static_cast<int>((aLen + 3u) & ~3u);
    }
    return false;
}

// Espera o socket ficar pronto (leitura ou escrita) até o prazo absoluto deadlineMs (GetTickCount64)
bool wait_socket_until(SOCKET s, bool forWrite, uint64_t deadlineMs) {
    const uint64_t now = GetTickCount64();
    if (now >= deadlineMs) return false;
    const uint64_t rem = deadlineMs - now;
    fd_set set, exc;
    FD_ZERO(&set);
    FD_ZERO(&exc);
    FD_SET(s, &set);
    FD_SET(s, &exc);
    timeval tv{};
    tv.tv_sec  = static_cast<long>(rem / 1000);
    tv.tv_usec = static_cast<long>((rem % 1000) * 1000);
    const int r = forWrite ? select(0, nullptr, &set, &exc, &tv) : select(0, &set, nullptr, &exc, &tv);
    return r > 0 && FD_ISSET(s, &set);
}

// HTTP/1.1 simples por TCP IPv4 com orçamento TOTAL de tempo (connect não bloqueante + envio + leitura).
// Antes o connect era bloqueante e podia travar o stop() por ~20 s com o roteador fora do ar.
bool http_exchange_v4(const std::string& host, uint16_t port, const std::string& rawRequest,
                      std::string& outResponse, int timeoutMs = 2000) {
    outResponse.clear();
    const uint64_t deadline = GetTickCount64() + static_cast<uint64_t>(std::max(100, timeoutMs));

    addrinfo hints{};
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags    = AI_NUMERICHOST;  // O roteador UPnP sempre informa um IP; nada de DNS bloqueante aqui
    addrinfo* res = nullptr;
    const std::string portStr = std::to_string(port);
    if (getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res) != 0 || !res) {
        hints.ai_flags = 0;
        if (getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res) != 0 || !res) return false;
    }

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        freeaddrinfo(res);
        return false;
    }
    net::set_nonblocking(s);

    const int rc = connect(s, res->ai_addr, static_cast<int>(res->ai_addrlen));
    freeaddrinfo(res);
    if (rc != 0) {
        if (WSAGetLastError() != WSAEWOULDBLOCK || !wait_socket_until(s, true, deadline)) {
            closesocket(s);
            return false;
        }
        int err = 0;
        int errLen = sizeof(err);
        getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &errLen);
        if (err != 0) {
            closesocket(s);
            return false;
        }
    }

    size_t sent = 0;
    while (sent < rawRequest.size()) {
        const int n = send(s, rawRequest.data() + sent, static_cast<int>(rawRequest.size() - sent), 0);
        if (n > 0) {
            sent += static_cast<size_t>(n);
        } else if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK && wait_socket_until(s, true, deadline)) {
            continue;
        } else {
            closesocket(s);
            return false;
        }
    }

    char buf[4096];
    while (outResponse.size() < 65536) {
        const int n = recv(s, buf, sizeof(buf), 0);
        if (n > 0) {
            outResponse.append(buf, static_cast<size_t>(n));
        } else if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
            if (!wait_socket_until(s, false, deadline)) break;
        } else {
            break;  // Fechamento (fim da resposta) ou erro
        }
    }
    closesocket(s);
    return !outResponse.empty();
}

std::string extract_xml_tag(const std::string& xml, const std::string& tagName, size_t startPos = 0) {
    const std::string low = to_lower_ascii(xml);
    const std::string openTag = "<" + to_lower_ascii(tagName);
    const std::string closeTag = "</" + to_lower_ascii(tagName) + ">";
    const size_t a = low.find(openTag, startPos);
    if (a == std::string::npos) return {};
    const size_t gt = low.find('>', a);
    if (gt == std::string::npos) return {};
    const size_t b = low.find(closeTag, gt + 1);
    if (b == std::string::npos) return {};
    return trim_ws(xml.substr(gt + 1, b - gt - 1));
}

bool parse_http_url(const std::string& url, std::string& outHost, uint16_t& outPort, std::string& outPath) {
    std::string u = trim_ws(url);
    const std::string low = to_lower_ascii(u);
    if (low.rfind("http://", 0) != 0) return false;
    u = u.substr(7);
    const size_t slash = u.find('/');
    const std::string hostPort = (slash == std::string::npos) ? u : u.substr(0, slash);
    outPath = (slash == std::string::npos) ? "/" : u.substr(slash);

    const size_t colon = hostPort.rfind(':');
    if (colon != std::string::npos) {
        outHost = hostPort.substr(0, colon);
        outPort = static_cast<uint16_t>(std::atoi(hostPort.substr(colon + 1).c_str()));
        if (outPort == 0) outPort = 80;
    } else {
        outHost = hostPort;
        outPort = 80;
    }
    return !outHost.empty();
}

bool send_upnp_soap(const UpnpGatewayInfo& info, const std::string& action, const std::string& bodyInner,
                    std::string& outResp, int timeoutMs = 2000) {
    if (info.host.empty() || info.controlPath.empty() || info.serviceType.empty()) return false;
    const std::string soap =
        "<?xml version=\"1.0\"?>\r\n"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
        "<s:Body><u:" + action + " xmlns:u=\"" + info.serviceType + "\">" +
        bodyInner +
        "</u:" + action + "></s:Body></s:Envelope>";

    const std::string req =
        "POST " + info.controlPath + " HTTP/1.1\r\n"
        "HOST: " + info.host + ":" + std::to_string(info.httpPort) + "\r\n"
        "CONTENT-TYPE: text/xml; charset=\"utf-8\"\r\n"
        "CONTENT-LENGTH: " + std::to_string(soap.size()) + "\r\n"
        "SOAPACTION: \"" + info.serviceType + "#" + action + "\"\r\n"
        "CONNECTION: close\r\n\r\n" + soap;
    return http_exchange_v4(info.host, info.httpPort, req, outResp, timeoutMs);
}

std::vector<std::string> split_pipe(const std::string& s) {
    std::vector<std::string> out;
    size_t start = 0;
    while (true) {
        const size_t pos = s.find('|', start);
        if (pos == std::string::npos) {
            out.push_back(s.substr(start));
            break;
        }
        out.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return out;
}

}  // namespace

bool DirectNat::is_cgnat_ipv4(const std::string& ip) {
    uint8_t o[4]{};
    if (!parse_ipv4_octets(ip, o)) return false;
    return (o[0] == 100u && o[1] >= 64u && o[1] <= 127u);
}

bool DirectNat::is_private_or_cgnat_ipv4(const std::string& ip) {
    uint8_t o[4]{};
    if (!parse_ipv4_octets(ip, o)) return true;
    if (o[0] == 10u || o[0] == 127u || o[0] == 0u) return true;
    if (o[0] == 192u && o[1] == 168u) return true;
    if (o[0] == 172u && o[1] >= 16u && o[1] <= 31u) return true;
    if (o[0] == 169u && o[1] == 254u) return true;
    if (o[0] == 100u && o[1] >= 64u && o[1] <= 127u) return true;
    return false;
}

std::string DirectNat::detect_primary_lan_ipv4() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return {};
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port   = htons(53);
    inet_pton(AF_INET, "1.1.1.1", &dst.sin_addr);
    std::string out;
    if (connect(s, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) == 0) {
        sockaddr_in local{};
        int len = sizeof(local);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
            char buf[INET_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf))) out = buf;
        }
    }
    closesocket(s);
    return out;
}

std::string DirectNat::detect_global_ipv6() {
    SOCKET s = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return {};
    sockaddr_in6 dst{};
    dst.sin6_family = AF_INET6;
    dst.sin6_port   = htons(53);
    inet_pton(AF_INET6, "2606:4700:4700::1111", &dst.sin6_addr);
    std::string out;
    if (connect(s, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) == 0) {
        sockaddr_in6 local{};
        int len = sizeof(local);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
            // IPv6 unicast global começa com 2000::/3 (primeiro byte 0x20..0x3F)
            const uint8_t b0 = local.sin6_addr.s6_addr[0];
            if ((b0 & 0xE0u) == 0x20u) {
                char buf[INET6_ADDRSTRLEN]{};
                if (inet_ntop(AF_INET6, &local.sin6_addr, buf, sizeof(buf))) out = buf;
            }
        }
    }
    closesocket(s);
    return out;
}

std::string DirectNat::generate_random_hex_key_128() {
    uint8_t bytes[16]{};
    if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        const uint64_t t = GetTickCount64();
        std::memcpy(bytes, &t, sizeof(t));
        const DWORD pid = GetCurrentProcessId();
        std::memcpy(bytes + 8, &pid, sizeof(pid));
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(32);
    for (uint8_t b : bytes) {
        hex.push_back(kHex[(b >> 4) & 0x0Fu]);
        hex.push_back(kHex[b & 0x0Fu]);
    }
    return hex;
}

bool DirectNat::stun_query_v4(SOCKET boundUdp4, const char* stunHost, uint16_t stunPort,
                              std::string& outIp, uint16_t& outPort, int timeoutMs) {
    if (boundUdp4 == INVALID_SOCKET || !stunHost || stunPort == 0) return false;

    addrinfo hints{};
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    const std::string portStr = std::to_string(stunPort);
    if (getaddrinfo(stunHost, portStr.c_str(), &hints, &res) != 0 || !res) return false;

    uint8_t req[20]{};
    wr16(req, 0x0001u);
    wr16(req + 2, 0u);
    wr32(req + 4, kStunMagicCookie);
    BCryptGenRandom(nullptr, req + 8, 12, BCRYPT_USE_SYSTEM_PREFERRED_RNG);

    const int sent = sendto(boundUdp4, reinterpret_cast<const char*>(req), sizeof(req), 0,
                            res->ai_addr, static_cast<int>(res->ai_addrlen));
    freeaddrinfo(res);
    if (sent != sizeof(req)) return false;

    const uint64_t deadline = GetTickCount64() + static_cast<uint64_t>(std::max(200, timeoutMs));
    while (GetTickCount64() < deadline) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(boundUdp4, &rfds);
        const uint64_t rem = deadline - GetTickCount64();
        timeval tv{};
        tv.tv_sec  = static_cast<long>(rem / 1000);
        tv.tv_usec = static_cast<long>((rem % 1000) * 1000);
        if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) break;

        uint8_t resp[512]{};
        sockaddr_in from{};
        int fromLen = sizeof(from);
        const int n = recvfrom(boundUdp4, reinterpret_cast<char*>(resp), sizeof(resp), 0,
                               reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n >= 20 && parse_stun_response(resp, n, req + 8, AF_INET, outIp, outPort)) {
            return true;
        }
    }
    return false;
}

bool DirectNat::stun_query_v6(SOCKET boundUdp6, const char* stunHost, uint16_t stunPort,
                              std::string& outIp, uint16_t& outPort, int timeoutMs) {
    if (boundUdp6 == INVALID_SOCKET || !stunHost || stunPort == 0) return false;

    addrinfo hints{};
    hints.ai_family   = AF_INET6;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    const std::string portStr = std::to_string(stunPort);
    if (getaddrinfo(stunHost, portStr.c_str(), &hints, &res) != 0 || !res) return false;

    uint8_t req[20]{};
    wr16(req, 0x0001u);
    wr16(req + 2, 0u);
    wr32(req + 4, kStunMagicCookie);
    BCryptGenRandom(nullptr, req + 8, 12, BCRYPT_USE_SYSTEM_PREFERRED_RNG);

    const int sent = sendto(boundUdp6, reinterpret_cast<const char*>(req), sizeof(req), 0,
                            res->ai_addr, static_cast<int>(res->ai_addrlen));
    freeaddrinfo(res);
    if (sent != sizeof(req)) return false;

    const uint64_t deadline = GetTickCount64() + static_cast<uint64_t>(std::max(200, timeoutMs));
    while (GetTickCount64() < deadline) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(boundUdp6, &rfds);
        const uint64_t rem = deadline - GetTickCount64();
        timeval tv{};
        tv.tv_sec  = static_cast<long>(rem / 1000);
        tv.tv_usec = static_cast<long>((rem % 1000) * 1000);
        if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) break;

        uint8_t resp[512]{};
        sockaddr_in6 from{};
        int fromLen = sizeof(from);
        const int n = recvfrom(boundUdp6, reinterpret_cast<char*>(resp), sizeof(resp), 0,
                               reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n >= 20 && parse_stun_response(resp, n, req + 8, AF_INET6, outIp, outPort)) {
            return true;
        }
    }
    return false;
}

bool DirectNat::upnp_discover_and_map(const std::string& localLanIpv4,
                                      uint16_t internalUdpPort,
                                      uint16_t externalUdpPort,
                                      UpnpGatewayInfo& outInfo,
                                      bool createMapping) {
    outInfo = UpnpGatewayInfo{};

    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return false;

    sockaddr_in mcast{};
    mcast.sin_family = AF_INET;
    mcast.sin_port   = htons(1900);
    inet_pton(AF_INET, "239.255.255.250", &mcast.sin_addr);

    static constexpr const char* kSearchTargets[] = {
        "urn:schemas-upnp-org:device:InternetGatewayDevice:1",
        "urn:schemas-upnp-org:device:InternetGatewayDevice:2",
        "urn:schemas-upnp-org:service:WANIPConnection:1",
    };
    for (const char* st : kSearchTargets) {
        const std::string msg =
            "M-SEARCH * HTTP/1.1\r\n"
            "HOST: 239.255.255.250:1900\r\n"
            "MAN: \"ssdp:discover\"\r\n"
            "MX: 1\r\n"
            "ST: " + std::string(st) + "\r\n\r\n";
        sendto(s, msg.data(), static_cast<int>(msg.size()), 0,
               reinterpret_cast<const sockaddr*>(&mcast), sizeof(mcast));
    }

    std::string location;
    const uint64_t deadline = GetTickCount64() + 1400;
    while (GetTickCount64() < deadline && location.empty()) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        const uint64_t rem = deadline - GetTickCount64();
        timeval tv{};
        tv.tv_sec  = static_cast<long>(rem / 1000);
        tv.tv_usec = static_cast<long>((rem % 1000) * 1000);
        if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) break;

        char buf[2048]{};
        const int n = recvfrom(s, buf, sizeof(buf) - 1, 0, nullptr, nullptr);
        if (n <= 0) continue;
        std::istringstream iss(std::string(buf, static_cast<size_t>(n)));
        std::string line;
        while (std::getline(iss, line)) {
            const std::string low = to_lower_ascii(line);
            if (low.rfind("location:", 0) == 0) {
                location = trim_ws(line.substr(9));
                break;
            }
        }
    }
    closesocket(s);
    if (location.empty()) return false;

    std::string host, descPath;
    uint16_t httpPort = 80;
    if (!parse_http_url(location, host, httpPort, descPath)) return false;

    std::string xmlResp;
    const std::string getReq =
        "GET " + descPath + " HTTP/1.1\r\n"
        "HOST: " + host + ":" + std::to_string(httpPort) + "\r\n"
        "CONNECTION: close\r\n\r\n";
    if (!http_exchange_v4(host, httpPort, getReq, xmlResp, 1800)) return false;

    static constexpr const char* kWanServices[] = {
        "urn:schemas-upnp-org:service:WANIPConnection:1",
        "urn:schemas-upnp-org:service:WANIPConnection:2",
        "urn:schemas-upnp-org:service:WANPPPConnection:1",
    };

    const std::string xmlLow = to_lower_ascii(xmlResp);
    for (const char* svc : kWanServices) {
        const size_t pos = xmlLow.find(to_lower_ascii(svc));
        if (pos == std::string::npos) continue;
        const std::string ctrl = extract_xml_tag(xmlResp, "controlURL", pos);
        if (ctrl.empty()) continue;

        outInfo.found       = true;
        outInfo.locationUrl = location;
        outInfo.host        = host;
        outInfo.httpPort    = httpPort;
        outInfo.serviceType = svc;
        outInfo.gatewayName = extract_xml_tag(xmlResp, "friendlyName", 0);
        if (ctrl.front() == '/') {
            outInfo.controlPath = ctrl;
        } else if (to_lower_ascii(ctrl).rfind("http://", 0) == 0) {
            std::string h2, p2;
            uint16_t port2 = 80;
            if (parse_http_url(ctrl, h2, port2, p2)) {
                outInfo.host        = h2;
                outInfo.httpPort    = port2;
                outInfo.controlPath = p2;
            }
        } else {
            outInfo.controlPath = "/" + ctrl;
        }
        break;
    }
    if (!outInfo.found) return false;

    // 1. Lê o IP externo informado pelo roteador (revela CGNAT 100.64.0.0/10 na hora!)
    std::string extResp;
    if (send_upnp_soap(outInfo, "GetExternalIPAddress", "", extResp)) {
        outInfo.externalIp = extract_xml_tag(extResp, "NewExternalIPAddress", 0);
    }

    // 2. Opcionalmente adiciona um mapeamento de porta UDP no roteador (lease de 1 h, renovado pelo DirectTunnel)
    if (createMapping && upnp_add_mapping(outInfo, localLanIpv4, internalUdpPort, externalUdpPort, 3600, 2000)) {
        outInfo.mapped     = true;
        outInfo.mappedPort = externalUdpPort;
    }
    return outInfo.found;
}

bool DirectNat::upnp_add_mapping(const UpnpGatewayInfo& info, const std::string& localLanIpv4,
                                 uint16_t internalUdpPort, uint16_t externalUdpPort,
                                 int leaseSeconds, int timeoutMs) {
    if (!info.found || localLanIpv4.empty() || internalUdpPort == 0 || externalUdpPort == 0) return false;
    const std::string body =
        "<NewRemoteHost></NewRemoteHost>"
        "<NewExternalPort>" + std::to_string(externalUdpPort) + "</NewExternalPort>"
        "<NewProtocol>UDP</NewProtocol>"
        "<NewInternalPort>" + std::to_string(internalUdpPort) + "</NewInternalPort>"
        "<NewInternalClient>" + localLanIpv4 + "</NewInternalClient>"
        "<NewEnabled>1</NewEnabled>"
        "<NewPortMappingDescription>SplitForge DirectNet</NewPortMappingDescription>"
        "<NewLeaseDuration>" + std::to_string(std::max(0, leaseSeconds)) + "</NewLeaseDuration>";
    std::string mapResp;
    return send_upnp_soap(info, "AddPortMapping", body, mapResp, timeoutMs) &&
           mapResp.find("200 OK") != std::string::npos;
}

bool DirectNat::upnp_delete_mapping(const UpnpGatewayInfo& info, uint16_t externalUdpPort, int timeoutMs) {
    if (!info.found || externalUdpPort == 0) return false;
    const std::string body =
        "<NewRemoteHost></NewRemoteHost>"
        "<NewExternalPort>" + std::to_string(externalUdpPort) + "</NewExternalPort>"
        "<NewProtocol>UDP</NewProtocol>";
    std::string resp;
    return send_upnp_soap(info, "DeletePortMapping", body, resp, timeoutMs) &&
           resp.find("200 OK") != std::string::npos;
}

NatProbeResult DirectNat::probe_network(SOCKET boundUdp6, uint16_t localV6Port,
                                        SOCKET boundUdp4, uint16_t localV4Port,
                                        bool tryUpnpMap) {
    NatProbeResult r;
    r.localLanIpv4 = detect_primary_lan_ipv4();

    // 1. IPv6 global direto + sondagem STUN (contorna totalmente o CGNAT IPv4 do provedor!)
    SOCKET s6 = boundUdp6;
    bool own6 = false;
    if (s6 == INVALID_SOCKET) {
        s6 = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
        if (s6 != INVALID_SOCKET) {
            DWORD v6only = 1;
            setsockopt(s6, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof(v6only));
            sockaddr_in6 b{};
            b.sin6_family = AF_INET6;
            b.sin6_port   = htons(localV6Port);
            bind(s6, reinterpret_cast<const sockaddr*>(&b), sizeof(b));
            sockaddr_in6 bound{};
            int blen = sizeof(bound);
            if (getsockname(s6, reinterpret_cast<sockaddr*>(&bound), &blen) == 0) {
                localV6Port = ntohs(bound.sin6_port);
            }
            own6 = true;
        }
    }
    if (s6 != INVALID_SOCKET) {
        struct StunEp { const char* host; uint16_t port; };
        static constexpr StunEp kStun6[] = {
            {"stun.cloudflare.com", 3478},
            {"stun.l.google.com",   19302},
        };
        for (const auto& ep : kStun6) {
            if (stun_query_v6(s6, ep.host, ep.port, r.publicIpv6, r.publicIpv6Port, 1100)) {
                r.hasPublicIpv6 = true;
                break;
            }
        }
        if (!r.hasPublicIpv6) {
            const std::string g6 = detect_global_ipv6();
            if (!g6.empty() && localV6Port != 0) {
                r.hasPublicIpv6  = true;
                r.publicIpv6     = g6;
                r.publicIpv6Port = localV6Port;
            }
        }
        if (own6) closesocket(s6);
    }

    // 2. Sondagem STUN IPv4 em várias portas (443, 3478, 19302) para lidar com filtros de porta do provedor e detectar NAT Cone vs. Simétrico
    SOCKET s4 = boundUdp4;
    bool own4 = false;
    if (s4 == INVALID_SOCKET) {
        s4 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s4 != INVALID_SOCKET) {
            sockaddr_in b{};
            b.sin_family      = AF_INET;
            b.sin_addr.s_addr = htonl(INADDR_ANY);
            b.sin_port        = htons(localV4Port);
            bind(s4, reinterpret_cast<const sockaddr*>(&b), sizeof(b));
            sockaddr_in bound{};
            int blen = sizeof(bound);
            if (getsockname(s4, reinterpret_cast<sockaddr*>(&bound), &blen) == 0) {
                localV4Port = ntohs(bound.sin_port);
            }
            own4 = true;
        }
    }
    if (s4 != INVALID_SOCKET) {
        struct StunEp { const char* host; uint16_t port; };
        static constexpr StunEp kStun4[] = {
            {"stun.nextcloud.com",  443},
            {"stun.cloudflare.com", 3478},
            {"stun.l.google.com",   19302},
        };
        std::string ipA, ipB;
        uint16_t portA = 0, portB = 0;
        for (const auto& ep : kStun4) {
            std::string ip;
            uint16_t port = 0;
            if (stun_query_v4(s4, ep.host, ep.port, ip, port, 900)) {
                if (ipA.empty()) {
                    ipA = ip; portA = port;
                } else {
                    ipB = ip; portB = port;
                    break;
                }
            }
        }
        if (!ipA.empty()) {
            r.hasPublicIpv4  = true;
            r.publicIpv4     = ipA;
            r.publicIpv4Port = portA;
            r.isIpv4ConeNat  = (!ipB.empty() && ipA == ipB && portA == portB);
        }
        if (own4) closesocket(s4);
    }

    // 3. Descoberta de roteador UPnP IGD + mapeamento automático opcional de porta UDP
    const uint16_t mapPort = localV4Port ? localV4Port : 47590;
    upnp_discover_and_map(r.localLanIpv4, mapPort, mapPort, r.upnp, tryUpnpMap);
    if (r.upnp.found && !r.upnp.externalIp.empty()) {
        r.routerBehindCgnat = is_cgnat_ipv4(r.upnp.externalIp);
        if (!r.hasPublicIpv4 && !is_private_or_cgnat_ipv4(r.upnp.externalIp)) {
            r.hasPublicIpv4  = true;
            r.publicIpv4     = r.upnp.externalIp;
            r.publicIpv4Port = mapPort;
        }
    }

    // Monta um resumo de status claro em português
    if (r.hasPublicIpv6 && r.routerBehindCgnat) {
        r.summary = "IPv6 Publico Direto pronto (ignora o CGNAT IPv4 da operadora) + STUN IPv4";
    } else if (r.hasPublicIpv6 && r.upnp.mapped) {
        r.summary = "IPv6 Publico Direto + IPv4 UPnP aberto automaticamente";
    } else if (r.hasPublicIpv6) {
        r.summary = "IPv6 Publico Direto pronto (sem VPN)";
    } else if (r.upnp.mapped && !r.routerBehindCgnat) {
        r.summary = "IPv4 Publico com porta aberta via UPnP (" + r.upnp.gatewayName + ")";
    } else if (r.hasPublicIpv4) {
        r.summary = r.routerBehindCgnat
                        ? "Operadora em CGNAT IPv4 (use Hole Punch SFP ou habilite IPv6 no roteador)"
                        : "IPv4 STUN pronto para Hole Punching direto";
    } else {
        r.summary = "Rede local pronta (sem resposta STUN/IPv6 externa no momento)";
    }
    return r;
}

std::string DirectNat::encode_direct_invite(const DirectInvite& inv) {
    auto opt = [](const std::string& s) -> std::string { return s.empty() ? "-" : s; };
    return "SF3|" + opt(inv.hostIpv6) + "|" + opt(inv.hostIpv4) + "|" +
           std::to_string(inv.v6Port) + "|" + std::to_string(inv.v4Port) + "|" +
           opt(inv.hostLanIpv4) + "|" + inv.sessionKeyHex + "|" +
           std::to_string(inv.steamPort) + "|" + std::to_string(inv.photonPort) + "|" +
           std::to_string(inv.gamePort) + "|" + std::to_string(inv.accountOffset) +
           (inv.lanPort ? "|" + std::to_string(inv.lanPort) : std::string());
}

namespace {
// Campo de porta do convite: 1 a 5 dígitos, sem sinal nem lixo no fim, no máximo 65535 (0 = "não tem")
bool parse_port_field(const std::string& s, uint16_t& out) {
    if (s.empty() || s.size() > 5) return false;
    uint32_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<uint32_t>(c - '0');
    }
    if (v > 65535) return false;
    out = static_cast<uint16_t>(v);
    return true;
}
}  // namespace

bool DirectNat::decode_direct_invite(const std::string& raw, DirectInvite& out) {
    return decode_direct_invite(raw, out, nullptr);
}

bool DirectNat::decode_direct_invite(const std::string& raw, DirectInvite& out, std::string* outErr) {
    auto fail = [&](const std::string& msg) {
        if (outErr) *outErr = msg;
        return false;
    };
    const std::string s = trim_ws(raw);
    const auto parts = split_pipe(s);
    if (!parts.empty() && (parts[0] == "SF2" || parts[0] == "SF1")) {
        return fail("Este convite (" + parts[0] + ") é de uma versão antiga do SplitForge. Peça ao Host para "
                    "atualizar o SplitForge e gerar um convite novo (SF3).");
    }
    if (parts.empty() || parts[0] != "SF3") {
        return fail("Isto não é um Convite Direto do SplitForge. Peça ao Host para clicar em "
                    "'Copiar Convite Direto' e cole o código inteiro.");
    }
    if (parts.size() != 11 && parts.size() != 12) {  // 12º campo (opcional): porta local do Host na LAN
        return fail("O convite está incompleto ou foi cortado. Copie o código inteiro de novo.");
    }
    if (parts[6].size() != 32) return fail("O convite tem uma chave de sessão inválida. Peça um convite novo ao Host.");
    for (char c : parts[6]) {
        const bool isHex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!isHex) return fail("O convite tem uma chave de sessão inválida. Peça um convite novo ao Host.");
    }

    auto unopt = [](const std::string& p) -> std::string { return (p == "-") ? "" : p; };
    DirectInvite inv;
    inv.hostIpv6      = unopt(parts[1]);
    inv.hostIpv4      = unopt(parts[2]);
    inv.hostLanIpv4   = unopt(parts[5]);
    inv.sessionKeyHex = to_lower_ascii(parts[6]);
    // Portas: só dígitos e até 65535. Antes o atoi deixava "70000" virar 4464 e "-1" virar 65535 sem nenhum aviso.
    if (!parse_port_field(parts[3], inv.v6Port) || !parse_port_field(parts[4], inv.v4Port) ||
        !parse_port_field(parts[7], inv.steamPort) || !parse_port_field(parts[8], inv.photonPort) ||
        !parse_port_field(parts[9], inv.gamePort)) {
        return fail("O convite tem uma porta inválida (o código pode ter sido alterado). Copie o código inteiro de novo.");
    }
    inv.accountOffset = std::clamp(std::atoi(parts[10].c_str()), 0, 1000);
    if (parts.size() == 12 && !parse_port_field(parts[11], inv.lanPort)) {
        return fail("O convite tem uma porta inválida (o código pode ter sido alterado). Copie o código inteiro de novo.");
    }

    if (inv.hostIpv6.empty() && inv.hostIpv4.empty() && inv.hostLanIpv4.empty()) {
        return fail("O convite não traz nenhum endereço do Host. Peça um convite novo ao Host.");
    }
    if (inv.v6Port == 0 && inv.v4Port == 0) return fail("O convite não traz a porta do Host. Peça um convite novo ao Host.");
    if (inv.steamPort == 0) inv.steamPort = 47584;
    if (inv.photonPort == 0) inv.photonPort = 5058;
    out = std::move(inv);
    if (outErr) outErr->clear();
    return true;
}

std::string DirectNat::encode_punch_return(const PunchReturnCode& pr) {
    auto opt = [](const std::string& s) -> std::string { return s.empty() ? "-" : s; };
    return "SFP|" + opt(pr.guestIpv6) + "|" + opt(pr.guestIpv4) + "|" +
           std::to_string(pr.v6Port) + "|" + std::to_string(pr.v4Port) + "|" +
           opt(pr.guestLanIpv4) + (pr.lanPort ? "|" + std::to_string(pr.lanPort) : std::string());
}

bool DirectNat::decode_punch_return(const std::string& raw, PunchReturnCode& out) {
    const std::string s = trim_ws(raw);
    const auto parts = split_pipe(s);
    if ((parts.size() != 6 && parts.size() != 7) || parts[0] != "SFP") return false;  // 7º: porta local na LAN
    auto unopt = [](const std::string& p) -> std::string { return (p == "-") ? "" : p; };

    PunchReturnCode pr;
    pr.guestIpv6    = unopt(parts[1]);
    pr.guestIpv4    = unopt(parts[2]);
    if (!parse_port_field(parts[3], pr.v6Port) || !parse_port_field(parts[4], pr.v4Port)) return false;
    pr.guestLanIpv4 = unopt(parts[5]);
    if (parts.size() == 7 && !parse_port_field(parts[6], pr.lanPort)) return false;
    if (pr.guestIpv6.empty() && pr.guestIpv4.empty() && pr.guestLanIpv4.empty()) return false;
    out = std::move(pr);
    return true;
}

}  // namespace sf
