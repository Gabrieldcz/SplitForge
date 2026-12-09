#include "core/network/lan_network.hpp"

#include "shared/utf8_util.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include <algorithm>
#include <cstdio>
#include <set>

namespace sf {

namespace {

std::string classify_adapter(const std::string& name, const std::string& desc, const std::string& ip, bool& isVpn) {
    const std::string combined = to_lower_ascii(name + " " + desc);
    if (combined.find("tailscale") != std::string::npos || ip.rfind("100.", 0) == 0) {
        isVpn = true;
        return "Tailscale";
    }
    if (combined.find("radmin") != std::string::npos || ip.rfind("26.", 0) == 0) {
        isVpn = true;
        return "Radmin VPN";
    }
    if (combined.find("zerotier") != std::string::npos) {
        isVpn = true;
        return "ZeroTier";
    }
    if (combined.find("hamachi") != std::string::npos || ip.rfind("25.", 0) == 0) {
        isVpn = true;
        return "Hamachi";
    }
    if (combined.find("wireguard") != std::string::npos) {
        isVpn = true;
        return "WireGuard";
    }
    isVpn = false;
    return "LAN Local";
}

bool parse_ipv4_u32(std::string_view ip, uint32_t& outHostOrder) {
    unsigned a = 0, b = 0, c = 0, d = 0;
    int consumed = 0;
    const std::string s(ip);
    if (std::sscanf(s.c_str(), "%u.%u.%u.%u%n", &a, &b, &c, &d, &consumed) != 4) return false;
    if (consumed != static_cast<int>(s.size())) return false;
    if (a > 255 || b > 255 || c > 255 || d > 255) return false;
    outHostOrder = (a << 24) | (b << 16) | (c << 8) | d;
    return true;
}

std::string format_ipv4_u32(uint32_t v) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u",
                  (v >> 24) & 0xFFu, (v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu);
    return buf;
}

std::string trim_str(std::string_view s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return std::string(s.substr(a, b - a));
}

}  // namespace

bool LanNetwork::is_valid_ipv4(std::string_view ip) {
    uint32_t v = 0;
    return parse_ipv4_u32(trim_str(ip), v);
}

std::string LanNetwork::compute_ipv4_broadcast(const std::string& ipv4, uint8_t prefixLength) {
    uint32_t addr = 0;
    if (!parse_ipv4_u32(ipv4, addr)) return {};
    if (prefixLength == 0 || prefixLength >= 32) return ipv4;
    const uint32_t mask = (~0u) << (32u - prefixLength);
    const uint32_t bcast = addr | (~mask);
    return format_ipv4_u32(bcast);
}

std::vector<NetworkAdapterInfo> LanNetwork::enumerate_ipv4_adapters() {
    std::vector<NetworkAdapterInfo> out;

    ULONG bufLen = 32 * 1024;
    std::vector<uint8_t> buf(bufLen);
    ULONG rc = GetAdaptersAddresses(
        AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
        nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &bufLen);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(bufLen);
        rc = GetAdaptersAddresses(
            AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
            nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &bufLen);
    }
    if (rc != NO_ERROR) return out;

    for (auto* aa = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()); aa != nullptr; aa = aa->Next) {
        if (aa->OperStatus != IfOperStatusUp) continue;
        if (aa->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;

        const std::string friendly = aa->FriendlyName ? wide_to_utf8(aa->FriendlyName) : "";
        const std::string desc     = aa->Description ? wide_to_utf8(aa->Description) : "";
        const std::string lowerAll = to_lower_ascii(friendly + " " + desc);

        // Ignora switches virtuais internos do WSL / Hyper-V que não são adaptadores de LAN/VPN do usuário
        if (lowerAll.find("vethernet (wsl") != std::string::npos ||
            lowerAll.find("vethernet (default switch") != std::string::npos) {
            continue;
        }

        for (auto* ua = aa->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
            if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
            auto* sin = reinterpret_cast<sockaddr_in*>(ua->Address.lpSockaddr);
            char ipBuf[INET_ADDRSTRLEN]{};
            if (!inet_ntop(AF_INET, &sin->sin_addr, ipBuf, sizeof(ipBuf))) continue;

            const std::string ip(ipBuf);
            if (ip == "127.0.0.1" || ip.rfind("169.254.", 0) == 0) continue;

            NetworkAdapterInfo info;
            info.friendlyName  = friendly.empty() ? desc : friendly;
            info.ipv4          = ip;
            info.broadcastIpv4 = compute_ipv4_broadcast(ip, ua->OnLinkPrefixLength);
            info.kind          = classify_adapter(friendly, desc, ip, info.isVirtualLan);
            out.push_back(std::move(info));
        }
    }

    // Coloca as LANs virtuais (Tailscale / Radmin / ZeroTier) primeiro, pois são as melhores para jogar entre estados
    std::stable_sort(out.begin(), out.end(), [](const NetworkAdapterInfo& a, const NetworkAdapterInfo& b) {
        return a.isVirtualLan && !b.isVirtualLan;
    });
    return out;
}

std::string LanNetwork::encode_invite_code(const InviteCode& inv) {
    return "SF1|" + trim_str(inv.hostIp) + "|" + std::to_string(inv.port) + "|" + std::to_string(inv.accountOffset);
}

bool LanNetwork::decode_invite_code(std::string_view raw, InviteCode& out) {
    const std::string s = trim_str(raw);
    if (s.rfind("SF1|", 0) != 0) return false;

    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= s.size()) {
        const size_t sep = s.find('|', start);
        if (sep == std::string::npos) {
            parts.push_back(s.substr(start));
            break;
        }
        parts.push_back(s.substr(start, sep - start));
        start = sep + 1;
    }
    if (parts.size() != 4) return false;
    if (!is_valid_ipv4(parts[1])) return false;

    try {
        size_t used1 = 0, used2 = 0;
        const int port   = std::stoi(parts[2], &used1);
        const int offset = std::stoi(parts[3], &used2);
        if (used1 != parts[2].size() || used2 != parts[3].size()) return false;  // "47584abc" não é porta
        if (port < 1024 || port > 65535 || offset < 0 || offset > 1000) return false;
        out.hostIp        = parts[1];
        out.port          = static_cast<uint16_t>(port);
        out.accountOffset = offset;
        return true;
    } catch (...) {
        return false;
    }
}

std::vector<std::string> LanNetwork::build_broadcast_targets(
    const std::vector<std::string>& profileBroadcasts,
    const std::vector<std::string>& remotePeerIps,
    bool includeLocalSubnets,
    const std::vector<NetworkAdapterInfo>& adapters) {
    std::vector<std::string> out;
    std::set<std::string> seen;

    auto push = [&](std::string_view raw) {
        const std::string entry = trim_str(raw);
        if (entry.empty()) return;
        const size_t colon = entry.find(':');
        if (colon != std::string::npos) {
            const std::string ipPart   = entry.substr(0, colon);
            const std::string portPart = entry.substr(colon + 1);
            if (!is_valid_ipv4(ipPart) || portPart.empty()) return;
            try {
                size_t idx = 0;
                const int port = std::stoi(portPart, &idx);
                if (idx != portPart.size() || port < 1 || port > 65535) return;
            } catch (...) {
                return;
            }
        } else if (!is_valid_ipv4(entry)) {
            return;
        }
        if (seen.insert(entry).second) out.push_back(entry);
    };

    // Sempre inclui o loopback primeiro para as instâncias locais de tela dividida se descobrirem na hora
    push("127.0.0.1");

    for (const auto& ip : profileBroadcasts) push(ip);

    if (includeLocalSubnets) {
        for (const auto& a : adapters) {
            if (!a.broadcastIpv4.empty() && a.broadcastIpv4 != a.ipv4) {
                push(a.broadcastIpv4);
            }
        }
    }

    for (const auto& peer : remotePeerIps) push(peer);
    return out;
}

}  // namespace sf
