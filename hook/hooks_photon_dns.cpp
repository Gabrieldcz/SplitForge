#include <winsock2.h>
#include <ws2tcpip.h>

#include "hook/hook_state.hpp"

#include <MinHook.h>

#include <cctype>
#include <cstring>
#include <cwctype>
#include <string>

namespace sf::hook {

namespace {

using GetAddrInfoAFn   = INT(WSAAPI*)(PCSTR, PCSTR, const ADDRINFOA*, PADDRINFOA*);
using GetAddrInfoWFn   = INT(WSAAPI*)(PCWSTR, PCWSTR, const ADDRINFOW*, PADDRINFOW*);
using GetAddrInfoExWFn = INT(WSAAPI*)(PCWSTR, PCWSTR, DWORD, LPGUID, const ADDRINFOEXW*, PADDRINFOEXW*,
                                      struct timeval*, LPOVERLAPPED, LPLOOKUPSERVICE_COMPLETION_ROUTINE, LPHANDLE);
using GetHostByNameFn  = hostent*(WSAAPI*)(const char*);

GetAddrInfoAFn   g_origGetAddrInfoA   = nullptr;
GetAddrInfoWFn   g_origGetAddrInfoW   = nullptr;
GetAddrInfoExWFn g_origGetAddrInfoExW = nullptr;
GetHostByNameFn  g_origGetHostByName  = nullptr;

char    g_targetIpA[64]{};
wchar_t g_targetIpW[64]{};

bool ends_with_ci_a(const std::string& s, const char* suffix) {
    const size_t slen = std::strlen(suffix);
    if (s.size() < slen) return false;
    return s.compare(s.size() - slen, slen, suffix) == 0;
}

bool is_photon_hostname_a(const char* host) {
    if (!host || host[0] == '\0') return false;
    std::string low;
    low.reserve(std::strlen(host));
    for (const char* p = host; *p; ++p) {
        if (*p == '.' && *(p + 1) == '\0') continue;  // remove o ponto final do DNS
        low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
    }
    return ends_with_ci_a(low, ".photonengine.io") || low == "photonengine.io" ||
           ends_with_ci_a(low, ".photonengine.com") || low == "photonengine.com" ||
           ends_with_ci_a(low, ".photonengine.cn") || low == "photonengine.cn" ||
           ends_with_ci_a(low, ".exitgames.com") || low == "exitgames.com" ||
           ends_with_ci_a(low, ".exitgames.cn") || low == "exitgames.cn" ||
           ends_with_ci_a(low, ".exitgamescloud.com") || low == "exitgamescloud.com";
}

bool is_photon_hostname_w(const wchar_t* host) {
    if (!host || host[0] == L'\0') return false;
    std::string ascii;
    for (const wchar_t* p = host; *p; ++p) {
        if (*p > 0x7F) return false;
        ascii.push_back(static_cast<char>(*p));
    }
    return is_photon_hostname_a(ascii.c_str());
}

INT WSAAPI Detour_getaddrinfo(PCSTR pNodeName, PCSTR pServiceName, const ADDRINFOA* pHints, PADDRINFOA* ppResult) {
    if (is_active() && has_flag(sf::HookFlag_PhotonRedirect) && g_targetIpA[0] != '\0' && is_photon_hostname_a(pNodeName)) {
        ADDRINFOA localHints{};
        if (pHints) {
            localHints = *pHints;
            if (localHints.ai_family == AF_UNSPEC) localHints.ai_family = AF_INET;
            localHints.ai_flags = (localHints.ai_flags & ~AI_CANONNAME) | AI_NUMERICHOST;
        } else {
            localHints.ai_family = AF_INET;
            localHints.ai_flags  = AI_NUMERICHOST;
        }
        if (state().sharedCfg) {
            const LONG n = InterlockedIncrement(&state().sharedCfg->photonDnsRedirects);
            if (n <= 4) hook_log("Redirected Photon DNS (getaddrinfo): %s -> %s", pNodeName, g_targetIpA);
        }
        return g_origGetAddrInfoA ? g_origGetAddrInfoA(g_targetIpA, pServiceName, &localHints, ppResult) : WSAHOST_NOT_FOUND;
    }
    return g_origGetAddrInfoA ? g_origGetAddrInfoA(pNodeName, pServiceName, pHints, ppResult) : WSAHOST_NOT_FOUND;
}

INT WSAAPI Detour_GetAddrInfoW(PCWSTR pNodeName, PCWSTR pServiceName, const ADDRINFOW* pHints, PADDRINFOW* ppResult) {
    if (is_active() && has_flag(sf::HookFlag_PhotonRedirect) && g_targetIpW[0] != L'\0' && is_photon_hostname_w(pNodeName)) {
        ADDRINFOW localHints{};
        if (pHints) {
            localHints = *pHints;
            if (localHints.ai_family == AF_UNSPEC) localHints.ai_family = AF_INET;
            localHints.ai_flags = (localHints.ai_flags & ~AI_CANONNAME) | AI_NUMERICHOST;
        } else {
            localHints.ai_family = AF_INET;
            localHints.ai_flags  = AI_NUMERICHOST;
        }
        if (state().sharedCfg) {
            const LONG n = InterlockedIncrement(&state().sharedCfg->photonDnsRedirects);
            if (n <= 4) hook_log("Redirected Photon DNS (GetAddrInfoW): %ls -> %s", pNodeName, g_targetIpA);
        }
        return g_origGetAddrInfoW ? g_origGetAddrInfoW(g_targetIpW, pServiceName, &localHints, ppResult) : WSAHOST_NOT_FOUND;
    }
    return g_origGetAddrInfoW ? g_origGetAddrInfoW(pNodeName, pServiceName, pHints, ppResult) : WSAHOST_NOT_FOUND;
}

INT WSAAPI Detour_GetAddrInfoExW(PCWSTR pName, PCWSTR pServiceName, DWORD dwNameSpace, LPGUID lpNspId,
                                 const ADDRINFOEXW* hints, PADDRINFOEXW* ppResult, struct timeval* timeout,
                                 LPOVERLAPPED lpOverlapped, LPLOOKUPSERVICE_COMPLETION_ROUTINE lpCompletionRoutine,
                                 LPHANDLE lpHandle) {
    if (is_active() && has_flag(sf::HookFlag_PhotonRedirect) && g_targetIpW[0] != L'\0' && is_photon_hostname_w(pName)) {
        // Hints estáticos com AI_NUMERICHOST evitam qualquer uso de pilha após o retorno em chamadas assíncronas (lpOverlapped)
        // e resolvem IPv4 numérico na hora, dentro do processo, mesmo offline!
        static const ADDRINFOEXW kStaticIpv4Hints = []() {
            ADDRINFOEXW h{};
            h.ai_family = AF_INET;
            h.ai_flags  = AI_NUMERICHOST;
            return h;
        }();
        ADDRINFOEXW localHints{};
        const ADDRINFOEXW* hintsUse = &kStaticIpv4Hints;
        const bool isAsync = (lpOverlapped != nullptr || lpCompletionRoutine != nullptr);
        if (hints) {
            if (isAsync && (hints->ai_family == AF_INET || hints->ai_family == AF_UNSPEC) &&
                hints->ai_socktype == 0 && hints->ai_protocol == 0) {
                hintsUse = &kStaticIpv4Hints;
            } else if (!isAsync) {
                localHints = *hints;
                if (localHints.ai_family == AF_UNSPEC) localHints.ai_family = AF_INET;
                localHints.ai_flags = (localHints.ai_flags & ~AI_CANONNAME) | AI_NUMERICHOST;
                hintsUse = &localHints;
            } else {
                // Assíncrono com socktype/protocol personalizado: passa direto os hints persistentes do chamador (nunca memória de pilha!)
                hintsUse = hints;
            }
        }
        if (state().sharedCfg) {
            const LONG n = InterlockedIncrement(&state().sharedCfg->photonDnsRedirects);
            if (n <= 4) hook_log("Redirected Photon DNS (GetAddrInfoExW): %ls -> %s", pName, g_targetIpA);
        }
        return g_origGetAddrInfoExW
                   ? g_origGetAddrInfoExW(g_targetIpW, pServiceName, dwNameSpace, lpNspId, hintsUse,
                                          ppResult, timeout, lpOverlapped, lpCompletionRoutine, lpHandle)
                   : WSAHOST_NOT_FOUND;
    }
    return g_origGetAddrInfoExW
               ? g_origGetAddrInfoExW(pName, pServiceName, dwNameSpace, lpNspId, hints,
                                      ppResult, timeout, lpOverlapped, lpCompletionRoutine, lpHandle)
               : WSAHOST_NOT_FOUND;
}

hostent* WSAAPI Detour_gethostbyname(const char* name) {
    if (is_active() && has_flag(sf::HookFlag_PhotonRedirect) && g_targetIpA[0] != '\0' && is_photon_hostname_a(name)) {
        if (state().sharedCfg) {
            const LONG n = InterlockedIncrement(&state().sharedCfg->photonDnsRedirects);
            if (n <= 4) hook_log("Redirected Photon DNS (gethostbyname): %s -> %s", name, g_targetIpA);
        }
        return g_origGetHostByName ? g_origGetHostByName(g_targetIpA) : nullptr;
    }
    return g_origGetHostByName ? g_origGetHostByName(name) : nullptr;
}

}  // namespace

bool install_photon_dns_hooks() {
    const auto& cfg = state().cfg;
    if (cfg.photonTargetIp[0] == '\0') return false;

    std::strncpy(g_targetIpA, cfg.photonTargetIp, sizeof(g_targetIpA) - 1);
    g_targetIpA[sizeof(g_targetIpA) - 1] = '\0';
    for (size_t i = 0; i < sizeof(g_targetIpA) && g_targetIpA[i] != '\0'; ++i) {
        g_targetIpW[i] = static_cast<wchar_t>(static_cast<unsigned char>(g_targetIpA[i]));
        g_targetIpW[i + 1] = L'\0';
    }

    HMODULE ws2 = GetModuleHandleW(L"ws2_32.dll");
    if (!ws2) ws2 = LoadLibraryW(L"ws2_32.dll");
    if (!ws2) {
        hook_log("Could not load ws2_32.dll for Photon DNS redirect.");
        return false;
    }

    auto hook_ws = [&](const char* fn, void* detour, void** orig) -> bool {
        void* addr = reinterpret_cast<void*>(GetProcAddress(ws2, fn));
        if (!addr) return false;
        return MH_CreateHook(addr, detour, orig) == MH_OK;
    };

    bool ok = false;
    ok |= hook_ws("getaddrinfo",   reinterpret_cast<void*>(&Detour_getaddrinfo),   reinterpret_cast<void**>(&g_origGetAddrInfoA));
    ok |= hook_ws("GetAddrInfoW",  reinterpret_cast<void*>(&Detour_GetAddrInfoW),  reinterpret_cast<void**>(&g_origGetAddrInfoW));
    ok |= hook_ws("GetAddrInfoExW",reinterpret_cast<void*>(&Detour_GetAddrInfoExW),reinterpret_cast<void**>(&g_origGetAddrInfoExW));
    ok |= hook_ws("gethostbyname", reinterpret_cast<void*>(&Detour_gethostbyname), reinterpret_cast<void**>(&g_origGetHostByName));

    if (ok) {
        record_active_hook_flag(sf::HookFlag_PhotonRedirect);
        hook_log("Installed in-process Photon DNS redirect hooks (*.photonengine.io / *.exitgames.com -> %s).", g_targetIpA);
    }
    return ok;
}

}  // namespace sf::hook
