#include <winsock2.h>
#include <ws2tcpip.h>
#include <shlobj.h>
#include <windows.h>
#include <xinput.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "shared/ipc_protocol.hpp"
#include "shared/utf8_util.hpp"

namespace {

std::atomic<int> g_sawFocusLossInOrigWndProc{0};
std::atomic<int> g_sawMouseClicksInOrigWndProc{0};
std::atomic<int> g_sawCharsInOrigWndProc{0};

LRESULT CALLBACK DummyWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_KILLFOCUS ||
        (msg == WM_ACTIVATE && LOWORD(wParam) == WA_INACTIVE) ||
        (msg == WM_ACTIVATEAPP && wParam == FALSE)) {
        g_sawFocusLossInOrigWndProc.fetch_add(1);
    } else if (msg == WM_LBUTTONDOWN) {
        g_sawMouseClicksInOrigWndProc.fetch_add(1);
    } else if (msg == WM_CHAR) {
        g_sawCharsInOrigWndProc.fetch_add(1);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

using WindowsCreateStringFn    = HRESULT(WINAPI*)(LPCWSTR, UINT32, void**);
using WindowsDeleteStringFn    = HRESULT(WINAPI*)(void*);
using RoGetActivationFactoryFn = HRESULT(WINAPI*)(void*, REFIID, void**);

// Estruturas da ABI do Steamworks e auxiliares de despacho por vtable — CADA slot medido diretamente na steam_api64.dll real da Valve!
#pragma pack(push, 8)
struct SteamCallbackMsg {
    int32_t  hSteamUser;
    int32_t  iCallback;
    uint8_t* pubParam;
    int32_t  cubParam;
};
struct SteamLobbyCreated {
    int32_t  eResult;
    uint64_t ulSteamIDLobby;
};
struct SteamLobbyMatchList {
    uint32_t nLobbiesMatching;
};
struct SteamLobbyEnter {
    uint64_t ulSteamIDLobby;
    uint32_t rgfChatPermissions;
    bool     bLocked;
    uint32_t eChatRoomEnterResponse;
};
#pragma pack(pop)

template <typename Fn>
Fn vslot(void* iface, size_t slot) {
    auto** vt = *reinterpret_cast<void***>(iface);
    return reinterpret_cast<Fn>(vt[slot]);
}

int run_steam_lan_proof(const std::wstring& role, const std::wstring& outFile, const std::wstring& syncFile) {
    // 1. Verifica TODAS as APIs do registro virtual do Steam (RegOpenKeyExW+RegQueryValueExW, RegGetValueW, RegGetValueA)
    std::wstring dll64Open;
    std::wstring dll64GetW;
    std::string  dll64GetA;
    {
        HKEY hAct = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam\\ActiveProcess", 0, KEY_READ, &hAct) == ERROR_SUCCESS && hAct) {
            wchar_t buf[520]{};
            DWORD bytes = sizeof(buf);
            DWORD type = 0;
            if (RegQueryValueExW(hAct, L"SteamClientDll64", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &bytes) == ERROR_SUCCESS) {
                dll64Open = buf;
            }
            RegCloseKey(hAct);
        }
        wchar_t wbuf[520]{};
        DWORD wbytes = sizeof(wbuf);
        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam\\ActiveProcess", L"SteamClientDll64",
                         RRF_RT_REG_SZ, nullptr, wbuf, &wbytes) == ERROR_SUCCESS) {
            dll64GetW = wbuf;
        }
        char abuf[520]{};
        DWORD abytes = sizeof(abuf);
        if (RegGetValueA(HKEY_CURRENT_USER, "Software\\Valve\\Steam\\ActiveProcess", "SteamClientDll64",
                         RRF_RT_REG_SZ, nullptr, abuf, &abytes) == ERROR_SUCCESS) {
            dll64GetA = abuf;
        }
    }

    const int regOpenOk = (!dll64Open.empty() && std::filesystem::exists(dll64Open)) ? 1 : 0;
    const int regGetWOk = (!dll64GetW.empty() && dll64GetW == dll64Open) ? 1 : 0;
    const int regGetAOk = (!dll64GetA.empty() && dll64GetA == sf::wide_to_utf8(dll64Open)) ? 1 : 0;

    int         dllLoaded      = 0;
    int         loggedOn       = 0;
    uint64_t    steamId        = 0;
    std::string persona;
    uint64_t    lobbyId        = 0;
    int         lobbyJoined    = 0;
    int         maxMembersSeen = 0;
    std::string lobbyData;

    if (regOpenOk) {
        SetEnvironmentVariableW(L"SteamAppId", L"480");
        SetEnvironmentVariableW(L"SteamGameId", L"480");
        HMODULE hSc = LoadLibraryW(dll64Open.c_str());
        if (hSc) {
            dllLoaded = 1;
            using CreateInterfaceFn  = void* (*)(const char*, int*);
            using BGetCallbackFn     = bool (*)(int32_t, SteamCallbackMsg*);
            using FreeLastCallbackFn = void (*)(int32_t);
            auto fnCreateIface = reinterpret_cast<CreateInterfaceFn>(reinterpret_cast<void*>(GetProcAddress(hSc, "CreateInterface")));
            auto fnGetCb       = reinterpret_cast<BGetCallbackFn>(reinterpret_cast<void*>(GetProcAddress(hSc, "Steam_BGetCallback")));
            auto fnFreeCb      = reinterpret_cast<FreeLastCallbackFn>(reinterpret_cast<void*>(GetProcAddress(hSc, "Steam_FreeLastCallback")));

            int rc = 0;
            void* client = fnCreateIface ? fnCreateIface("SteamClient021", &rc) : nullptr;
            if (client && fnGetCb && fnFreeCb) {
                const int32_t pipe = vslot<int32_t(*)(void*)>(client, 0)(client);
                const int32_t user = vslot<int32_t(*)(void*, int32_t)>(client, 2)(client, pipe);

                void* sUser    = vslot<void*(*)(void*, int32_t, int32_t, const char*)>(client, 5)(client, user, pipe, "SteamUser023");
                void* sFriends = vslot<void*(*)(void*, int32_t, int32_t, const char*)>(client, 8)(client, user, pipe, "SteamFriends017");
                void* sUtils   = vslot<void*(*)(void*, int32_t, const char*)>(client, 9)(client, pipe, "SteamUtils010");
                void* sMatch   = vslot<void*(*)(void*, int32_t, int32_t, const char*)>(client, 10)(client, user, pipe, "SteamMatchMaking009");

                if (sUser) {
                    loggedOn = vslot<bool(*)(void*)>(sUser, 1)(sUser) ? 1 : 0;
                    uint64_t idOut = 0;
                    vslot<uint64_t*(*)(void*, uint64_t*)>(sUser, 2)(sUser, &idOut);
                    steamId = idOut;
                }
                if (sFriends) {
                    const char* p = vslot<const char*(*)(void*)>(sFriends, 0)(sFriends);
                    if (p) persona = p;
                }

                auto pump_callbacks = [&]() {
                    if (sUtils) {
                        // Medido diretamente em SteamAPI_ManualDispatch_RunFrame da steam_api64.dll da Valve (call [rax+0x70])
                        vslot<void(*)(void*)>(sUtils, 14)(sUtils);
                    }
                    SteamCallbackMsg cb{};
                    while (fnGetCb(pipe, &cb)) {
                        fnFreeCb(pipe);
                    }
                };

                auto wait_api_call = [&](uint64_t callHandle, void* outBuf, int bufSz, int expectedCb, DWORD maxMs) -> bool {
                    if (!sUtils || callHandle == 0) return false;
                    const uint64_t deadline = GetTickCount64() + maxMs;
                    while (GetTickCount64() < deadline) {
                        pump_callbacks();
                        bool failed = false;
                        if (vslot<bool(*)(void*, uint64_t, bool*)>(sUtils, 11)(sUtils, callHandle, &failed)) {
                            if (failed) return false;
                            bool resFailed = false;
                            return vslot<bool(*)(void*, uint64_t, void*, int, int, bool*)>(sUtils, 13)(
                                       sUtils, callHandle, outBuf, bufSz, expectedCb, &resFailed) && !resFailed;
                        }
                        Sleep(25);
                    }
                    return false;
                };

                if (sMatch && sUtils && loggedOn) {
                    if (role == L"host") {
                        // Cria um lobby LAN público real do Steamworks (máximo de 4 jogadores)
                        const uint64_t createCall = vslot<uint64_t(*)(void*, int, int)>(sMatch, 13)(sMatch, 2, 4);
                        SteamLobbyCreated created{};
                        if (wait_api_call(createCall, &created, sizeof(created), 513, 4000) && created.eResult == 1 && created.ulSteamIDLobby != 0) {
                            lobbyId = created.ulSteamIDLobby;
                            vslot<bool(*)(void*, uint64_t, const char*, const char*)>(sMatch, 20)(sMatch, lobbyId, "sf_proof", "LIVE_LAN_OK");
                            const char* d = vslot<const char*(*)(void*, uint64_t, const char*)>(sMatch, 19)(sMatch, lobbyId, "sf_proof");
                            if (d) lobbyData = d;
                            lobbyJoined = 1;
                            maxMembersSeen = vslot<int(*)(void*, uint64_t)>(sMatch, 17)(sMatch, lobbyId);

                            // Avisa o convidado que o lobby está aberto
                            {
                                std::ofstream sfOut(std::filesystem::path(syncFile), std::ios::binary | std::ios::trunc);
                                sfOut << lobbyId << "\n";
                            }

                            // Continua processando para que o convidado descubra via broadcast UDP, entre e sincronize os metadados
                            const uint64_t waitEnd = GetTickCount64() + 11500;
                            uint64_t seenTwoAt = 0;
                            while (GetTickCount64() < waitEnd) {
                                pump_callbacks();
                                const int m = vslot<int(*)(void*, uint64_t)>(sMatch, 17)(sMatch, lobbyId);
                                if (m > maxMembersSeen) maxMembersSeen = m;
                                if (maxMembersSeen >= 2) {
                                    if (seenTwoAt == 0) seenTwoAt = GetTickCount64();
                                    if (GetTickCount64() - seenTwoAt >= 600) break;
                                }
                                Sleep(30);
                            }
                        }
                    } else {
                        // Espera o host publicar o lobbyId no syncFile
                        uint64_t expectedLobby = 0;
                        const uint64_t syncDeadline = GetTickCount64() + 6000;
                        while (GetTickCount64() < syncDeadline) {
                            pump_callbacks();
                            if (std::filesystem::exists(syncFile)) {
                                std::ifstream ifs{std::filesystem::path(syncFile)};
                                if (ifs >> expectedLobby && expectedLobby != 0) break;
                            }
                            Sleep(30);
                        }

                        // Dá um instante ao gbe_fork para terminar o handshake de descoberta de pares antes do RequestLobbyList
                        for (int p = 0; p < 12; ++p) { pump_callbacks(); Sleep(30); }

                        // Descobre o lobby do host via broadcast UDP real na LAN (RequestLobbyList -> GetLobbyByIndex)
                        const uint64_t discDeadline = GetTickCount64() + 9500;
                        while (GetTickCount64() < discDeadline && lobbyId == 0) {
                            const uint64_t listCall = vslot<uint64_t(*)(void*)>(sMatch, 4)(sMatch);
                            SteamLobbyMatchList ml{};
                            if (wait_api_call(listCall, &ml, sizeof(ml), 510, 2600) && ml.nLobbiesMatching > 0) {
                                for (uint32_t idx = 0; idx < ml.nLobbiesMatching; ++idx) {
                                    uint64_t cand = 0;
                                    vslot<uint64_t*(*)(void*, uint64_t*, int)>(sMatch, 12)(sMatch, &cand, static_cast<int>(idx));
                                    if (cand != 0 && (expectedLobby == 0 || cand == expectedLobby)) {
                                        lobbyId = cand;
                                        break;
                                    }
                                }
                            }
                            if (lobbyId == 0) Sleep(150);
                        }

                        // Entra no lobby descoberto e verifica os dados replicados do lobby + quantidade de membros == 2
                        if (lobbyId != 0) {
                            const uint64_t joinCall = vslot<uint64_t(*)(void*, uint64_t)>(sMatch, 14)(sMatch, lobbyId);
                            SteamLobbyEnter entered{};
                            if (wait_api_call(joinCall, &entered, sizeof(entered), 504, 4000) && entered.eChatRoomEnterResponse == 1) {
                                lobbyJoined = 1;
                                const uint64_t settleEnd = GetTickCount64() + 2500;
                                while (GetTickCount64() < settleEnd) {
                                    pump_callbacks();
                                    const char* d = vslot<const char*(*)(void*, uint64_t, const char*)>(sMatch, 19)(sMatch, lobbyId, "sf_proof");
                                    if (d && d[0]) lobbyData = d;
                                    const int m = vslot<int(*)(void*, uint64_t)>(sMatch, 17)(sMatch, lobbyId);
                                    if (m > maxMembersSeen) maxMembersSeen = m;
                                    if (maxMembersSeen >= 2 && lobbyData == "LIVE_LAN_OK") {
                                        Sleep(350);
                                        pump_callbacks();
                                        break;
                                    }
                                    Sleep(30);
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    std::ofstream ofs(std::filesystem::path(outFile), std::ios::binary | std::ios::trunc);
    ofs << "REG_OPEN_OK=" << regOpenOk << "\n";
    ofs << "REG_GET_W_OK=" << regGetWOk << "\n";
    ofs << "REG_GET_A_OK=" << regGetAOk << "\n";
    ofs << "DLL_LOADED=" << dllLoaded << "\n";
    ofs << "LOGGED_ON=" << loggedOn << "\n";
    ofs << "STEAM_ID=" << steamId << "\n";
    ofs << "PERSONA=" << persona << "\n";
    ofs << "LOBBY_ID=" << lobbyId << "\n";
    ofs << "LOBBY_JOINED=" << lobbyJoined << "\n";
    ofs << "MAX_MEMBERS_SEEN=" << maxMembersSeen << "\n";
    ofs << "LOBBY_DATA=" << lobbyData << "\n";
    ofs.close();
    return 0;
}

int run_identity_vip_proof(const std::wstring& outFile, uint16_t hostTcpPort, uint16_t sharedBindPort) {
    // 1. Consulta todas as APIs de identidade do Windows (Advapi32 + Kernel32/KernelBase)
    wchar_t uBufW[128]{};
    DWORD uLenW = 128;
    const BOOL gotUW = GetUserNameW(uBufW, &uLenW);

    char uBufA[128]{};
    DWORD uLenA = 128;
    const BOOL gotUA = GetUserNameA(uBufA, &uLenA);

    wchar_t pcBufW[128]{};
    DWORD pcLenW = 128;
    const BOOL gotPcW = GetComputerNameW(pcBufW, &pcLenW);

    wchar_t pcExBufW[128]{};
    DWORD pcExLenW = 128;
    const BOOL gotPcExW = GetComputerNameExW(ComputerNameDnsHostname, pcExBufW, &pcExLenW);

    // 2. Consulta o hostname do Winsock + testa bind/connect/broadcast no IP de loopback virtual
    std::string hostName = "FAIL";
    int bindOk = 0;
    std::string boundIp = "FAIL";
    uint16_t boundPort = 0;
    int tcpConnectOk = 0;
    int vipBcastRxOk = 0;

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) {
        char hBuf[128]{};
        if (gethostname(hBuf, sizeof(hBuf)) == 0) {
            hostName = hBuf;
        }

        // 2a. Bind sem conflito em INADDR_ANY:<sharedBindPort> enquanto o host segura 127.0.0.1:<sharedBindPort> com exclusividade
        SOCKET sb = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sb != INVALID_SOCKET) {
            sockaddr_in ba{};
            ba.sin_family      = AF_INET;
            ba.sin_addr.s_addr = htonl(INADDR_ANY);
            ba.sin_port        = htons(sharedBindPort);
            if (bind(sb, reinterpret_cast<const sockaddr*>(&ba), sizeof(ba)) == 0) {
                bindOk = 1;
                sockaddr_in actual{};
                int alen = sizeof(actual);
                if (getsockname(sb, reinterpret_cast<sockaddr*>(&actual), &alen) == 0) {
                    char ipStr[64]{};
                    if (inet_ntop(AF_INET, &actual.sin_addr, ipStr, sizeof(ipStr))) boundIp = ipStr;
                    boundPort = ntohs(actual.sin_port);
                }
            }
            closesocket(sb);
        }

        // 2b. connect de cliente TCP sem bind para 127.0.0.1:<hostTcpPort> -> o hook PRECISA fazer bind do IP de origem 127.0.0.2!
        SOCKET sc = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sc != INVALID_SOCKET && hostTcpPort != 0) {
            sockaddr_in dst{};
            dst.sin_family = AF_INET;
            dst.sin_port   = htons(hostTcpPort);
            inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
            if (connect(sc, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) == 0) {
                const char* msg = "SF_VIP_PROOF";
                if (send(sc, msg, static_cast<int>(strlen(msg)), 0) == static_cast<int>(strlen(msg))) {
                    tcpConnectOk = 1;
                }
            }
            closesocket(sc);
        }

        // 2c. Listener UDP com bind via VirtualLoopbackIp (127.0.0.2) recebe o broadcast LAN espelhado!
        uint16_t bcastPort = static_cast<uint16_t>(sharedBindPort + 1);
        SOCKET su = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        SOCKET st = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (su != INVALID_SOCKET && st != INVALID_SOCKET) {
            sockaddr_in ua{};
            ua.sin_family      = AF_INET;
            ua.sin_addr.s_addr = htonl(INADDR_ANY);
            // A porta vizinha da porta TCP efêmera às vezes já está em uso por outro programa (UDP): procura uma livre
            bool bound = false;
            for (int tries = 0; tries < 64 && !bound; ++tries, ++bcastPort) {
                ua.sin_port = htons(bcastPort);
                bound = bind(su, reinterpret_cast<const sockaddr*>(&ua), sizeof(ua)) == 0;
                if (bound) break;
            }
            if (bound) {
                DWORD rto = 600;
                setsockopt(su, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
                BOOL bc = TRUE;
                setsockopt(st, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bc), sizeof(bc));
                sockaddr_in dst{};
                dst.sin_family      = AF_INET;
                dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
                dst.sin_port        = htons(bcastPort);
                const char* ping = "SF_VIP_BCAST";
                sendto(st, ping, static_cast<int>(strlen(ping)), 0,
                       reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                char rx[64]{};
                const int n = recvfrom(su, rx, sizeof(rx) - 1, 0, nullptr, nullptr);
                if (n > 0 && std::string(rx, static_cast<size_t>(n)) == "SF_VIP_BCAST") {
                    vipBcastRxOk = 1;
                }
            }
        }
        if (st != INVALID_SOCKET) closesocket(st);
        if (su != INVALID_SOCKET) closesocket(su);

        WSACleanup();
    }

    std::ofstream ofs(std::filesystem::path(outFile), std::ios::binary | std::ios::trunc);
    ofs << "USER_W=" << (gotUW ? sf::wide_to_utf8(uBufW) : "FAIL") << "\n";
    ofs << "USER_A=" << (gotUA ? std::string(uBufA) : "FAIL") << "\n";
    ofs << "PC_W=" << (gotPcW ? sf::wide_to_utf8(pcBufW) : "FAIL") << "\n";
    ofs << "PC_EX_W=" << (gotPcExW ? sf::wide_to_utf8(pcExBufW) : "FAIL") << "\n";
    ofs << "HOSTNAME=" << hostName << "\n";
    ofs << "BIND_OK=" << bindOk << "\n";
    ofs << "BOUND_IP=" << boundIp << "\n";
    ofs << "BOUND_PORT=" << boundPort << "\n";
    ofs << "TCP_CONNECT_OK=" << tcpConnectOk << "\n";
    ofs << "VIP_BCAST_RX_OK=" << vipBcastRxOk << "\n";
    ofs.close();
    return 0;
}

std::atomic<int> g_hardenSawKeyDown{0};

LRESULT CALLBACK HardenTestWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_KEYDOWN) {
        g_hardenSawKeyDown.fetch_add(1);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int run_hardening_proof(const std::wstring& outFile) {
    int syncOsAllowlistOk = 0;
    int syncGameIsoOk     = 0;
    int udpExclPortsOk    = 0;
    int udpLanSharedOk    = 0;
    int hidAltPrefixOk    = 0;
    int cdsAnsiOk         = 0;
    int p6KbmBlockedOk    = 0;
    int identityGameOk    = 0;

    // 1. Allowlist de sincronização do SO/GPU/áudio/escopo de PID vs. isolamento de mutex do jogo
    {
        HANDLE h1 = CreateEventW(nullptr, FALSE, FALSE, L"Local\\SvcctrlStartEvent_TestSF");
        const DWORD e1 = GetLastError();
        HANDLE h2 = CreateSemaphoreW(nullptr, 1, 1, L"Local\\DXEnableCapture_TestSF");
        const DWORD e2 = GetLastError();
        HANDLE h3 = CreateEventW(nullptr, FALSE, FALSE, L"Local\\FMOD_TestSF");
        const DWORD e3 = GetLastError();

        const std::wstring pidEvtName = L"Local\\UnityCrashHandler_" + std::to_wstring(GetCurrentProcessId());
        HANDLE hPid = CreateEventW(nullptr, FALSE, FALSE, pidEvtName.c_str());
        const std::wstring suffixedPidEvt = pidEvtName + L"_SF_P6";
        HANDLE hCheckSuffixed = OpenEventW(SYNCHRONIZE, FALSE, suffixedPidEvt.c_str());
        const bool pidNotRenamed = (hPid != nullptr && hCheckSuffixed == nullptr);
        if (hCheckSuffixed) CloseHandle(hCheckSuffixed);
        if (hPid) CloseHandle(hPid);

        if (h1 && e1 == ERROR_ALREADY_EXISTS &&
            h2 && e2 == ERROR_ALREADY_EXISTS &&
            h3 && e3 == ERROR_ALREADY_EXISTS &&
            pidNotRenamed) {
            syncOsAllowlistOk = 1;
        }
        if (h1) CloseHandle(h1);
        if (h2) CloseHandle(h2);
        if (h3) CloseHandle(h3);

        HANDLE hg = CreateMutexW(nullptr, FALSE, L"SplitForgeHardenGameMutex");
        const DWORD eg = GetLastError();
        if (hg && eg != ERROR_ALREADY_EXISTS) {
            syncGameIsoOk = 1;
        }
        if (hg) CloseHandle(hg);
    }

    // 2. Portas UDP exclusivas (Steam 47584, Unreal 7777, Source 27005, Valheim 2456, unicast 127.0.0.1:48999)
    //    vs. descoberta LAN compartilhada com curinga (INADDR_ANY:48914)
    {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) {
            auto check_exclusive_port = [](uint32_t bindIpHost, uint16_t port) -> bool {
                SOCKET a = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                SOCKET b = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                bool ok = false;
                if (a != INVALID_SOCKET && b != INVALID_SOCKET) {
                    sockaddr_in sa{};
                    sa.sin_family      = AF_INET;
                    sa.sin_addr.s_addr = htonl(bindIpHost);
                    sa.sin_port        = htons(port);
                    const int r1 = bind(a, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa));
                    const int r2 = bind(b, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa));
                    const int err2 = (r2 != 0) ? WSAGetLastError() : 0;
                    ok = (r1 == 0 && r2 != 0 && err2 == WSAEADDRINUSE);
                }
                if (b != INVALID_SOCKET) closesocket(b);
                if (a != INVALID_SOCKET) closesocket(a);
                return ok;
            };

            const bool exSteam   = check_exclusive_port(INADDR_ANY, 47584);
            const bool exUnreal  = check_exclusive_port(INADDR_ANY, 7777);
            const bool exSource  = check_exclusive_port(INADDR_ANY, 27005);
            const bool exValheim = check_exclusive_port(INADDR_ANY, 2456);
            const bool exUnicast = check_exclusive_port(0x7F000001u, 48999);
            if (exSteam && exUnreal && exSource && exValheim && exUnicast) {
                udpExclPortsOk = 1;
            }

            SOCKET d1 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            SOCKET d2 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (d1 != INVALID_SOCKET && d2 != INVALID_SOCKET) {
                sockaddr_in da{};
                da.sin_family      = AF_INET;
                da.sin_addr.s_addr = htonl(INADDR_ANY);
                da.sin_port        = htons(48914);
                if (bind(d1, reinterpret_cast<const sockaddr*>(&da), sizeof(da)) == 0 &&
                    bind(d2, reinterpret_cast<const sockaddr*>(&da), sizeof(da)) == 0) {
                    udpLanSharedOk = 1;
                }
            }
            if (d2 != INVALID_SOCKET) closesocket(d2);
            if (d1 != INVALID_SOCKET) closesocket(d1);
            WSACleanup();
        }
    }

    // 3. Prefixos alternativos de caminho HID (\\.\hid#, \??\hid#, GUID de interface alternativo) PRECISAM ser todos bloqueados
    {
        auto test_blocked = [](const wchar_t* p) -> bool {
            SetLastError(0);
            HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            const DWORD err = GetLastError();
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
                return false;
            }
            return err == ERROR_ACCESS_DENIED;
        };
        const bool bDot  = test_blocked(L"\\\\.\\hid#vid_dead&pid_beef#sf_harden_test#{4d1e55b2-f16f-11cf-88cb-001111000030}");
        const bool bNt   = test_blocked(L"\\??\\hid#vid_dead&pid_beef#sf_harden_test#{4d1e55b2-f16f-11cf-88cb-001111000030}");
        const bool bGuid = test_blocked(L"\\\\?\\hid#vid_dead&pid_beef#sf_harden_test#{11111111-2222-3333-4444-555555555555}");
        if (bDot && bNt && bGuid) {
            hidAltPrefixOk = 1;
        }
    }

    // 4. ChangeDisplaySettingsA(CDS_FULLSCREEN) em ANSI bloqueado sem efeitos colaterais
    {
        DEVMODEA dm{};
        dm.dmSize       = sizeof(dm);
        dm.dmFields     = DM_PELSWIDTH | DM_PELSHEIGHT;
        dm.dmPelsWidth  = 65535;
        dm.dmPelsHeight = 65535;
        if (ChangeDisplaySettingsA(&dm, CDS_FULLSCREEN) == DISP_CHANGE_SUCCESSFUL) {
            cdsAnsiOk = 1;
        }
    }

    // 5. Slot só HID de P5..P12 (kInputSlotHidOnly = -2) PRECISA bloquear WM_KEYDOWN do teclado via subclasse do WndProc
    {
        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = HardenTestWndProc;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"SplitForgeDummyTargetWnd";
        RegisterClassExW(&wc);

        HWND hw = CreateWindowExW(0, L"SplitForgeDummyTargetWnd", L"HardenP6", WS_OVERLAPPEDWINDOW,
                                  100, 100, 640, 480, nullptr, nullptr, wc.hInstance, nullptr);
        if (hw) {
            ShowWindow(hw, SW_SHOWNOACTIVATE);
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            g_hardenSawKeyDown.store(0);
            SendMessageW(hw, WM_KEYDOWN, 'W', 0);
            if (g_hardenSawKeyDown.load() == 0) {
                p6KbmBlockedOk = 1;
            }
            DestroyWindow(hw);
        }
    }

    // 6. GetComputerNameExW chamado pelo jogo continua falsificado como SplitForge-P6
    {
        wchar_t pc[64]{};
        DWORD len = 64;
        if (GetComputerNameExW(ComputerNameDnsHostname, pc, &len) && wcscmp(pc, L"SplitForge-P6") == 0) {
            identityGameOk = 1;
        }
    }

    // 7. APIs de leitura de teclado e mouse (GetAsyncKeyState / GetKeyState / GetKeyboardState) bloqueadas sem efeitos colaterais no slot de gamepad
    int kbmPollBlockedOk = 0;
    {
        BYTE kbd[256]{};
        std::memset(kbd, 0x80, sizeof(kbd));  // Preenche com valores diferentes de zero para provar que o hook zera o buffer
        const SHORT aks = GetAsyncKeyState('W');
        const SHORT ks  = GetKeyState(VK_LBUTTON);
        const BOOL gks  = GetKeyboardState(kbd);
        bool allZero = (gks != FALSE);
        for (BYTE b : kbd) {
            if (b != 0) { allZero = false; break; }
        }
        if (aks == 0 && ks == 0 && allZero) {
            kbmPollBlockedOk = 1;
        }
    }

    // 8. GetAddrInfoExW do DNS do Photon com AI_NUMERICHOST / redirecionamento seguro com overlapped resolve ns.photonengine.io -> 127.0.0.1
    int photonExDnsOk = 0;
    {
        WSADATA wsaDns{};
        if (WSAStartup(MAKEWORD(2, 2), &wsaDns) == 0) {
            ADDRINFOEXW* res = nullptr;
            ADDRINFOEXW hints{};
            hints.ai_family   = AF_UNSPEC;
            hints.ai_socktype = SOCK_DGRAM;
            const INT rc = GetAddrInfoExW(L"ns.photonengine.io", L"5058", NS_DNS, nullptr, &hints,
                                          &res, nullptr, nullptr, nullptr, nullptr);
            if (rc == 0 && res && res->ai_addr && res->ai_family == AF_INET) {
                char ipStr[64]{};
                auto* sin = reinterpret_cast<sockaddr_in*>(res->ai_addr);
                if (inet_ntop(AF_INET, &sin->sin_addr, ipStr, sizeof(ipStr)) && std::strcmp(ipStr, "127.0.0.1") == 0) {
                    photonExDnsOk = 1;
                }
            }
            if (res) FreeAddrInfoExW(res);
            WSACleanup();
        }
    }

    std::ofstream ofs(std::filesystem::path(outFile), std::ios::binary | std::ios::trunc);
    ofs << "SYNC_OS_ALLOWLIST_OK=" << syncOsAllowlistOk << "\n";
    ofs << "SYNC_GAME_ISO_OK=" << syncGameIsoOk << "\n";
    ofs << "UDP_EXCL_PORTS_OK=" << udpExclPortsOk << "\n";
    ofs << "UDP_LAN_SHARED_OK=" << udpLanSharedOk << "\n";
    ofs << "HID_ALT_PREFIX_OK=" << hidAltPrefixOk << "\n";
    ofs << "CDS_ANSI_OK=" << cdsAnsiOk << "\n";
    ofs << "P6_KBM_BLOCKED_OK=" << p6KbmBlockedOk << "\n";
    ofs << "IDENTITY_GAME_OK=" << identityGameOk << "\n";
    ofs << "KBM_POLL_BLOCKED_OK=" << kbmPollBlockedOk << "\n";
    ofs << "PHOTON_EX_DNS_OK=" << photonExDnsOk << "\n";
    ofs.close();
    return 0;
}

}  // namespace

// Prova do hook de Direct3D 9/8: pede tela cheia exclusiva SEM janela de foco. A chamada falha sem tocar no monitor
// (tela cheia e janela exigem uma janela), mas os parâmetros voltam com Windowed=TRUE se o hook trocou o pedido.
int run_d3d_fullscreen_proof(const std::wstring& outFile) {
    std::ofstream out(std::filesystem::path(outFile), std::ios::binary | std::ios::trunc);
    // D3D9: carregado em tempo de execução (passa pelo observador de LoadLibraryExW do hook)
    {
        struct PP9 {
            UINT w, h; DWORD fmt; UINT count; DWORD ms, msq, swap; HWND wnd; BOOL windowed, autoDs; DWORD dsFmt, flags;
            UINT refresh, interval;
        } pp{};
        pp.w = 640; pp.h = 480; pp.fmt = 22 /* X8R8G8B8 */; pp.count = 1; pp.swap = 1 /* DISCARD */;
        pp.windowed = FALSE; pp.refresh = 60; pp.interval = 1;
        HRESULT hr = E_FAIL;
        HMODULE m = LoadLibraryW(L"d3d9.dll");
        using Create9 = void*(WINAPI*)(UINT);
        auto create = m ? reinterpret_cast<Create9>(reinterpret_cast<void*>(GetProcAddress(m, "Direct3DCreate9"))) : nullptr;
        void* d3d = create ? create(32 /* D3D_SDK_VERSION */) : nullptr;
        if (d3d) {
            using CreateDev = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, DWORD, HWND, DWORD, PP9*, void**);
            void** vt = *reinterpret_cast<void***>(d3d);
            void* dev = nullptr;
            hr = reinterpret_cast<CreateDev>(vt[16])(d3d, 0, 1 /* HAL */, nullptr, 0x20 /* SOFTWARE_VP */, &pp, &dev);
            if (SUCCEEDED(hr) && dev) {
                using Rel = ULONG(STDMETHODCALLTYPE*)(void*);
                reinterpret_cast<Rel>((*reinterpret_cast<void***>(dev))[2])(dev);
            }
            using Rel = ULONG(STDMETHODCALLTYPE*)(void*);
            reinterpret_cast<Rel>(vt[2])(d3d);
        }
        out << "D3D9_CREATED=" << (d3d ? 1 : 0) << "\n";
        out << "D3D9_WINDOWED=" << (pp.windowed ? 1 : 0) << "\n";
        out << "D3D9_REFRESH=" << pp.refresh << "\n";
    }
    // D3D8 (o Windows 10/11 ainda traz o d3d8.dll)
    {
        struct PP8 {
            UINT w, h; DWORD fmt; UINT count; DWORD ms, swap; HWND wnd; BOOL windowed, autoDs; DWORD dsFmt, flags;
            UINT refresh, interval;
        } pp{};
        pp.w = 640; pp.h = 480; pp.fmt = 22; pp.count = 1; pp.swap = 1;
        pp.windowed = FALSE; pp.refresh = 60; pp.interval = 1;
        HMODULE m = LoadLibraryW(L"d3d8.dll");
        using Create8 = void*(WINAPI*)(UINT);
        auto create = m ? reinterpret_cast<Create8>(reinterpret_cast<void*>(GetProcAddress(m, "Direct3DCreate8"))) : nullptr;
        void* d3d = create ? create(220 /* D3D_SDK_VERSION do d3d8 */) : nullptr;
        if (d3d) {
            using CreateDev = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, DWORD, HWND, DWORD, PP8*, void**);
            void** vt = *reinterpret_cast<void***>(d3d);
            void* dev = nullptr;
            const HRESULT hr = reinterpret_cast<CreateDev>(vt[15])(d3d, 0, 1, nullptr, 0x20, &pp, &dev);
            using Rel = ULONG(STDMETHODCALLTYPE*)(void*);
            if (SUCCEEDED(hr) && dev) reinterpret_cast<Rel>((*reinterpret_cast<void***>(dev))[2])(dev);
            reinterpret_cast<Rel>(vt[2])(d3d);
        }
        out << "D3D8_CREATED=" << (d3d ? 1 : 0) << "\n";
        out << "D3D8_WINDOWED=" << (pp.windowed ? 1 : 0) << "\n";
        out << "D3D8_INTERVAL=" << pp.interval << "\n";
    }
    return 0;
}

// Conta os dispositivos enumerados (função comum: em 32 bits um lambda não vira callback stdcall)
BOOL CALLBACK dinput_count_cb(const void*, LPVOID ref) {
    ++*static_cast<int*>(ref);
    return TRUE;
}

// Prova do filtro de DirectInput em jogo antigo: cria primeiro um DirectInput8 Unicode (como o overlay da Steam faz),
// depois um ANSI (como um jogo antigo) e um DirectInput 7 ANSI (dinput.dll), e enumera os dispositivos em cada um.
int run_dinput_proof(const std::wstring& outFile) {
    std::ofstream out(std::filesystem::path(outFile), std::ios::binary | std::ios::trunc);
    static const GUID kIID_DI8W = {0xBF798031, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
    static const GUID kIID_DI8A = {0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
    using EnumCb   = BOOL(CALLBACK*)(const void*, LPVOID);
    using EnumFn   = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, EnumCb, LPVOID, DWORD);
    using RelFn    = ULONG(STDMETHODCALLTYPE*)(void*);
    auto enum_all = [&](void* di, DWORD devType = 0, DWORD flags = 0) {
        int n = 0;
        void** vt = *reinterpret_cast<void***>(di);
        reinterpret_cast<EnumFn>(vt[4])(di, devType, dinput_count_cb, &n, flags);
        return n;
    };
    HINSTANCE self = GetModuleHandleW(nullptr);
    if (HMODULE m8 = LoadLibraryW(L"dinput8.dll")) {
        using Create8 = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
        auto create = reinterpret_cast<Create8>(reinterpret_cast<void*>(GetProcAddress(m8, "DirectInput8Create")));
        void* w = nullptr;
        void* a = nullptr;
        if (create && SUCCEEDED(create(self, 0x0800, kIID_DI8W, &w, nullptr)) && w) out << "DI8W_ENUM=" << enum_all(w) << "\n";
        if (create && SUCCEEDED(create(self, 0x0800, kIID_DI8A, &a, nullptr)) && a) out << "DI8A_ENUM=" << enum_all(a) << "\n";
        if (a) reinterpret_cast<RelFn>((*reinterpret_cast<void***>(a))[2])(a);
        if (w) reinterpret_cast<RelFn>((*reinterpret_cast<void***>(w))[2])(w);
    }
    if (HMODULE m7 = LoadLibraryW(L"dinput.dll")) {
        using Create7A = HRESULT(WINAPI*)(HINSTANCE, DWORD, void**, LPUNKNOWN);
        auto create = reinterpret_cast<Create7A>(reinterpret_cast<void*>(GetProcAddress(m7, "DirectInputCreateA")));
        void* d7 = nullptr;
        if (create && SUCCEEDED(create(self, 0x0700, &d7, nullptr)) && d7) {
            // Só joysticks (DIDEVTYPE_JOYSTICK), como os jogos dessa época: enumerar tudo pelo dinput.dll de 64 bits
            // corrompe o heap dentro do próprio Windows 11, mesmo sem o SplitForge
            out << "DI7A_ENUM=" << enum_all(d7, 4u, 0u) << "\n";
            reinterpret_cast<RelFn>((*reinterpret_cast<void***>(d7))[2])(d7);
        }
    }
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    if (argc >= 3 && wcscmp(argv[1], L"--dinput-proof") == 0) {
        return run_dinput_proof(argv[2]);
    }
    if (argc >= 3 && wcscmp(argv[1], L"--d3d-fullscreen-proof") == 0) {
        return run_d3d_fullscreen_proof(argv[2]);
    }
    if (argc >= 5 && wcscmp(argv[1], L"--steam-lan-proof") == 0) {
        return run_steam_lan_proof(argv[2], argv[3], argv[4]);
    }
    if (argc >= 5 && wcscmp(argv[1], L"--identity-vip-proof") == 0) {
        const uint16_t hostTcpPort    = static_cast<uint16_t>(_wtoi(argv[3]));
        const uint16_t sharedBindPort = static_cast<uint16_t>(_wtoi(argv[4]));
        return run_identity_vip_proof(argv[2], hostTcpPort, sharedBindPort);
    }
    if (argc >= 3 && wcscmp(argv[1], L"--hardening-proof") == 0) {
        return run_hardening_proof(argv[2]);
    }
    const std::wstring outFile        = (argc >= 2) ? argv[1] : L"dummy_result.txt";
    const std::wstring blockedHidPath = (argc >= 3) ? argv[2] : L"";

    // 1. Testa o redirecionamento de SHGetKnownFolderPath(FOLDERID_LocalAppDataLow)
    std::string localLowUtf8;
    PWSTR rawPath = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppDataLow, 0, nullptr, &rawPath)) && rawPath) {
        localLowUtf8 = sf::wide_to_utf8(rawPath);
        CoTaskMemFree(rawPath);
    }

    // 2. Testa o remapeamento do XInputGetState (índice 0 e índice 1)
    XINPUT_STATE st0{}, st1{};
    const DWORD rc0 = XInputGetState(0, &st0);
    const DWORD rc1 = XInputGetState(1, &st1);

    // 3. Testa o bloqueio do WinRT Windows.Gaming.Input.Gamepad via combase!RoGetActivationFactory
    HRESULT winrtHr = S_OK;
    HMODULE combase = LoadLibraryW(L"combase.dll");
    if (combase) {
        auto fnCreate = reinterpret_cast<WindowsCreateStringFn>(
            reinterpret_cast<void*>(GetProcAddress(combase, "WindowsCreateString")));
        auto fnDelete = reinterpret_cast<WindowsDeleteStringFn>(
            reinterpret_cast<void*>(GetProcAddress(combase, "WindowsDeleteString")));
        auto fnRo = reinterpret_cast<RoGetActivationFactoryFn>(
            reinterpret_cast<void*>(GetProcAddress(combase, "RoGetActivationFactory")));
        if (fnCreate && fnDelete && fnRo) {
            const wchar_t* cls = L"Windows.Gaming.Input.Gamepad";
            void* hstr = nullptr;
            if (SUCCEEDED(fnCreate(cls, static_cast<UINT32>(wcslen(cls)), &hstr)) && hstr) {
                void* factory = nullptr;
                winrtHr = fnRo(hstr, IID_IUnknown, &factory);
                if (factory) reinterpret_cast<IUnknown*>(factory)->Release();
                fnDelete(hstr);
            }
        }
    }

    // 4. Testa a filtragem da lista de gamepads HID do RawInput e o spoof do IG_00
    int visibleHidGamepads = 0;
    std::string firstVisibleHidName;
    UINT numDevs = 0;
    if (GetRawInputDeviceList(nullptr, &numDevs, sizeof(RAWINPUTDEVICELIST)) == 0 && numDevs > 0) {
        std::vector<RAWINPUTDEVICELIST> list(numDevs);
        const UINT actual = GetRawInputDeviceList(list.data(), &numDevs, sizeof(RAWINPUTDEVICELIST));
        if (actual != static_cast<UINT>(-1)) {
            for (UINT i = 0; i < actual; ++i) {
                if (list[i].dwType != RIM_TYPEHID) continue;
                RID_DEVICE_INFO info{};
                info.cbSize = sizeof(info);
                UINT sz = sizeof(info);
                if (GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICEINFO, &info, &sz) != static_cast<UINT>(-1) &&
                    info.hid.usUsagePage == 0x01 &&
                    (info.hid.usUsage == 0x04 || info.hid.usUsage == 0x05 || info.hid.usUsage == 0x08)) {
                    ++visibleHidGamepads;
                    if (firstVisibleHidName.empty()) {
                        UINT chars = 0;
                        if (GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICENAME, nullptr, &chars) == 0 && chars > 0) {
                            std::wstring wname(chars, L'\0');
                            if (GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICENAME, wname.data(), &chars) != static_cast<UINT>(-1)) {
                                while (!wname.empty() && wname.back() == L'\0') wname.pop_back();
                                firstVisibleHidName = sf::wide_to_utf8(wname);
                            }
                        }
                    }
                }
            }
        }
    }

    // 5. Testa o bloqueio de HID no CreateFileW sobre blockedHidPath
    int blockedOpenDenied = -1;
    if (!blockedHidPath.empty()) {
        HANDLE h = CreateFileW(blockedHidPath.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED) {
            blockedOpenDenied = 1;
        } else {
            blockedOpenDenied = 0;
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        }
    }

    // 5b. Testa o registro virtual do Steam ColdClient (HKCU\Software\Valve\Steam\ActiveProcess)
    std::string virtSteamClient64;
    DWORD virtPid = 0;
    DWORD virtActiveUser = 0;
    std::string virtUniverse;
    HKEY hAct = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam\\ActiveProcess", 0, KEY_READ, &hAct) == ERROR_SUCCESS && hAct) {
        wchar_t dllBuf[520]{};
        DWORD bytes = sizeof(dllBuf);
        DWORD type = 0;
        if (RegQueryValueExW(hAct, L"SteamClientDll64", nullptr, &type, reinterpret_cast<LPBYTE>(dllBuf), &bytes) == ERROR_SUCCESS) {
            virtSteamClient64 = sf::wide_to_utf8(dllBuf);
        }
        bytes = sizeof(virtPid);
        RegQueryValueExW(hAct, L"pid", nullptr, &type, reinterpret_cast<LPBYTE>(&virtPid), &bytes);
        bytes = sizeof(virtActiveUser);
        RegQueryValueExW(hAct, L"ActiveUser", nullptr, &type, reinterpret_cast<LPBYTE>(&virtActiveUser), &bytes);
        wchar_t uniBuf[64]{};
        bytes = sizeof(uniBuf);
        if (RegQueryValueExW(hAct, L"Universe", nullptr, &type, reinterpret_cast<LPBYTE>(uniBuf), &bytes) == ERROR_SUCCESS) {
            virtUniverse = sf::wide_to_utf8(uniBuf);
        }
        RegCloseKey(hAct);
    }

    // 6. Testa o foco falso com subclasse do WndProc + WindowClamp + WS_EX_TOPMOST por cima da barra de tarefas
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = DummyWndProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SplitForgeDummyTargetWnd";
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowW(
        wc.lpszClassName, L"SplitForge Dummy Target",
        WS_OVERLAPPEDWINDOW, 50, 50, 320, 240,
        nullptr, nullptr, wc.hInstance, nullptr);

    int fakeFocusMatch = 0;
    int clampedWidth   = 0;
    int clampedHeight  = 0;
    int isTopmost      = 0;
    int kbmBlockedOk   = 0;
    int kbmUnlockedOk  = 0;
    int minimizeOk     = 0;
    int restoreClampOk = 0;
    int nvPbufRejectOk = 0;
    int maxBlockOk     = 0;

    if (hwnd) {
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        UpdateWindow(hwnd);

        PostMessageW(hwnd, WM_USER + 1, 0, 0);
        MSG msg{};
        for (int i = 0; i < 10; ++i) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            Sleep(10);
        }

        // Envia mensagens síncronas de perda de foco direto ao WndProc (exatamente como o Windows avisa o Unity!)
        SendMessageW(hwnd, WM_ACTIVATEAPP, FALSE, 0);
        SendMessageW(hwnd, WM_ACTIVATE, WA_INACTIVE, 0);
        SendMessageW(hwnd, WM_KILLFOCUS, 0, 0);

        // Testa o BlockKbmInput quando kbmUnlocked == 0 (deve bloquear cliques do mouse e digitação)
        SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(10, 10));
        SendMessageW(hwnd, WM_CHAR, 'G', 0);
        const int blockedClicks = g_sawMouseClicksInOrigWndProc.load();
        const int blockedChars  = g_sawCharsInOrigWndProc.load();

        // Simula a alternância ao vivo do Ctrl+Home (kbmUnlocked = 1 na memória compartilhada) -> os cliques precisam passar na hora!
        int unlockedClicks = -1;
        {
            const std::wstring shmName = sf::make_shared_mem_name(GetCurrentProcessId());
            HANDLE hShm = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, shmName.c_str());
            if (hShm) {
                auto* scfg = reinterpret_cast<sf::HookConfig*>(MapViewOfFile(hShm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(sf::HookConfig)));
                if (scfg) {
                    InterlockedExchange(&scfg->kbmUnlocked, 1);
                    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(10, 10));
                    unlockedClicks = g_sawMouseClicksInOrigWndProc.load();
                    InterlockedExchange(&scfg->kbmUnlocked, 0);
                    UnmapViewOfFile(scfg);
                }
                CloseHandle(hShm);
            }
        }
        kbmBlockedOk  = (blockedClicks == 0 && blockedChars == 0) ? 1 : 0;
        kbmUnlockedOk = (unlockedClicks >= 1) ? 1 : 0;

        SetWindowPos(hwnd, HWND_NOTOPMOST, 10, 10, 800, 600, SWP_NOACTIVATE);
        RECT actual{};
        if (GetWindowRect(hwnd, &actual)) {
            clampedWidth  = actual.right - actual.left;
            clampedHeight = actual.bottom - actual.top;
        }
        isTopmost = ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) ? 1 : 0;

        // Testa o minimizar/restaurar ao vivo do Ctrl+Down (minimized=1 pausa o WindowClamp e o WS_EX_TOPMOST sem efeitos colaterais!)
        {
            const std::wstring shmName = sf::make_shared_mem_name(GetCurrentProcessId());
            HANDLE hShm = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, shmName.c_str());
            if (hShm) {
                auto* scfg = reinterpret_cast<sf::HookConfig*>(MapViewOfFile(hShm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(sf::HookConfig)));
                if (scfg) {
                    InterlockedExchange(&scfg->minimized, 1);
                    SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                    ShowWindow(hwnd, SW_MINIMIZE);
                    minimizeOk = IsIconic(hwnd) ? 1 : 0;

                    InterlockedExchange(&scfg->minimized, 0);
                    ShowWindow(hwnd, SW_RESTORE);
                    SetWindowPos(hwnd, HWND_NOTOPMOST, 10, 10, 800, 600, SWP_NOACTIVATE);
                    RECT r2{};
                    if (GetWindowRect(hwnd, &r2) && (r2.right - r2.left) == 640 && (r2.bottom - r2.top) == 480) {
                        restoreClampOk = 1;
                    }
                    UnmapViewOfFile(scfg);
                }
                CloseHandle(hShm);
            }
        }

        if (GetForegroundWindow() == hwnd && GetActiveWindow() == hwnd) {
            fakeFocusMatch = 1;
        }

        // Teste de regressão: o NVOpenGLPbuffer oculto da NVIDIA (1920x1080) NUNCA pode roubar o mainHwnd!
        WNDCLASSEXW nvwc{};
        nvwc.cbSize        = sizeof(nvwc);
        nvwc.lpfnWndProc   = DefWindowProcW;
        nvwc.hInstance     = wc.hInstance;
        nvwc.lpszClassName = L"NVOpenGLPbuffer";
        RegisterClassExW(&nvwc);
        HWND nvHwnd = CreateWindowW(nvwc.lpszClassName, L"NVOpenGLPbuffer", WS_OVERLAPPEDWINDOW,
                                    0, 0, 1920, 1080, nullptr, nullptr, wc.hInstance, nullptr);
        if (nvHwnd) {
            SetWindowPos(nvHwnd, HWND_TOP, 0, 0, 1920, 1080, SWP_NOACTIVATE);
            if (GetForegroundWindow() == hwnd) nvPbufRejectOk = 1;
            DestroyWindow(nvHwnd);
        }
        UnregisterClassW(nvwc.lpszClassName, wc.hInstance);

        // Teste de regressão: ShowWindow(SW_MAXIMIZE) precisa ser bloqueado e continuar limitado a 640x480!
        ShowWindow(hwnd, SW_MAXIMIZE);
        RECT maxR{};
        if (GetWindowRect(hwnd, &maxR) && (maxR.right - maxR.left) == 640 && (maxR.bottom - maxR.top) == 480) {
            maxBlockOk = 1;
        }

        DestroyWindow(hwnd);
    }
    UnregisterClassW(wc.lpszClassName, wc.hInstance);

    // 7. Testa a falsificação de tela virtual / monitor (impede que jogos renderizem 2560x1440 dentro de um slot dividido!)
    const int smCx = GetSystemMetrics(SM_CXSCREEN);
    const int smCy = GetSystemMetrics(SM_CYSCREEN);

    RECT spiWa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &spiWa, 0);

    DEVMODEW dmCur{};
    dmCur.dmSize = sizeof(dmCur);
    const BOOL gotCurDm = EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dmCur);

    DEVMODEW dm0{};
    dm0.dmSize = sizeof(dm0);
    const BOOL gotMode0 = EnumDisplaySettingsW(nullptr, 0, &dm0);

    int enumModesCount = 0;
    DEVMODEW dmLoop{};
    dmLoop.dmSize = sizeof(dmLoop);
    while (enumModesCount < 2000 && EnumDisplaySettingsW(nullptr, static_cast<DWORD>(enumModesCount), &dmLoop)) {
        ++enumModesCount;
    }

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    HMONITOR hMon = MonitorFromPoint(POINT{120, 100}, MONITOR_DEFAULTTOPRIMARY);
    const BOOL gotMonInfo = GetMonitorInfoW(hMon, &mi);

    // 8. Testa o redirecionamento de DNS do Photon Cloud dentro do processo (ns.photonengine.io / ns.exitgames.com -> photonTargetIp)
    std::string photonDnsA = "FAIL";
    std::string photonDnsW = "FAIL";
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) {
        ADDRINFOA hintsA{};
        hintsA.ai_family = AF_INET;
        PADDRINFOA resA = nullptr;
        if (getaddrinfo("ns.photonengine.io", "5058", &hintsA, &resA) == 0 && resA && resA->ai_addr) {
            char ipBuf[64]{};
            auto* sin = reinterpret_cast<sockaddr_in*>(resA->ai_addr);
            if (inet_ntop(AF_INET, &sin->sin_addr, ipBuf, sizeof(ipBuf))) photonDnsA = ipBuf;
            freeaddrinfo(resA);
        }

        ADDRINFOW hintsW{};
        hintsW.ai_family = AF_INET;
        PADDRINFOW resW = nullptr;
        if (GetAddrInfoW(L"ns.exitgames.com", L"5058", &hintsW, &resW) == 0 && resW && resW->ai_addr) {
            char ipBuf[64]{};
            auto* sin = reinterpret_cast<sockaddr_in*>(resW->ai_addr);
            if (inet_ntop(AF_INET, &sin->sin_addr, ipBuf, sizeof(ipBuf))) photonDnsW = ipBuf;
            FreeAddrInfoW(resW);
        }
        WSACleanup();
    }

    // 9. Testa o isolamento de mutex de instância única (HookFlag_MutexIsolate)
    int mutexIsoNewOk    = 0;
    int mutexIsoSameAOk  = 0;
    int mutexAllowlistOk = 0;
    {
        HANDLE hmW = CreateMutexW(nullptr, FALSE, L"SplitForgeDummySingleInstMutex");
        const DWORD errW = GetLastError();
        if (hmW && errW != ERROR_ALREADY_EXISTS) mutexIsoNewOk = 1;

        HANDLE hmA = CreateMutexA(nullptr, FALSE, "SplitForgeDummySingleInstMutex");
        const DWORD errA = GetLastError();
        if (hmA && errA == ERROR_ALREADY_EXISTS) mutexIsoSameAOk = 1;

        HANDLE hmProt = CreateMutexW(nullptr, FALSE, L"Local\\SplitForge_ProtectedCheck");
        const DWORD errProt = GetLastError();
        if (hmProt && errProt == ERROR_ALREADY_EXISTS) mutexAllowlistOk = 1;

        if (hmProt) CloseHandle(hmProt);
        if (hmA) CloseHandle(hmA);
        if (hmW) CloseHandle(hmW);
    }

    // 10. Testa o isolamento do registro do jogo no HKCU por jogador (HookFlag_GameRegIsolate)
    int gameRegWriteOk = 0;
    {
        HKEY hGame = nullptr;
        DWORD disp = 0;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\SplitForgeDummyVendor\\DummyGame",
                            0, nullptr, 0, KEY_WRITE | KEY_READ, nullptr, &hGame, &disp) == ERROR_SUCCESS && hGame) {
            DWORD wVal = 1280;
            if (RegSetValueExW(hGame, L"TestWidth", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&wVal), sizeof(wVal)) == ERROR_SUCCESS) {
                gameRegWriteOk = 1;
            }
            RegCloseKey(hGame);
        }
    }

    // 11. Testa o isolamento dinâmico de joystick legado do WinMM + observador de LoadLibraryExW dinâmico do DXGI
    UINT winmmJoyCount = 999;
    if (HMODULE hWinmm = LoadLibraryW(L"winmm.dll")) {
        using JoyGetNumDevsFn = UINT(WINAPI*)();
        auto fnJoy = reinterpret_cast<JoyGetNumDevsFn>(reinterpret_cast<void*>(GetProcAddress(hWinmm, "joyGetNumDevs")));
        if (fnJoy) winmmJoyCount = fnJoy();
    }

    int dxgiFactoryOk = 0;
    if (HMODULE hDxgi = LoadLibraryW(L"dxgi.dll")) {
        using CreateDxgiFac1Fn = HRESULT(WINAPI*)(REFIID, void**);
        auto fnFac1 = reinterpret_cast<CreateDxgiFac1Fn>(reinterpret_cast<void*>(GetProcAddress(hDxgi, "CreateDXGIFactory1")));
        // IID_IDXGIFactory1 = {770aae78-f26f-4dba-a829-253c83d1b387}
        const GUID kIidFactory1 = {0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
        void* fac = nullptr;
        if (fnFac1 && SUCCEEDED(fnFac1(kIidFactory1, &fac)) && fac) {
            dxgiFactoryOk = 1;
            reinterpret_cast<IUnknown*>(fac)->Release();
        }
    }

    // 12. Testa o virtualizador nativo de sockets LAN e a ponte de broadcast (HookFlag_LanSocketBridge)
    int lanDualBindOk      = 0;
    int lanBcastMirrorOk   = 0;
    int steamPortExclOk    = 0;
    {
        WSADATA wsaLan{};
        if (WSAStartup(MAKEWORD(2, 2), &wsaLan) == 0) {
            constexpr uint16_t kTestLanPort = 48912;
            SOCKET s1 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            SOCKET s2 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            SOCKET tx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (s1 != INVALID_SOCKET && s2 != INVALID_SOCKET && tx != INVALID_SOCKET) {
                sockaddr_in bindAddr{};
                bindAddr.sin_family      = AF_INET;
                bindAddr.sin_addr.s_addr = htonl(INADDR_ANY);
                bindAddr.sin_port        = htons(kTestLanPort);

                // Quem chama NÃO define SO_REUSEADDR — nosso hook PRECISA permitir que os dois sockets façam bind na mesma porta!
                const int b1 = bind(s1, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr));
                const int b2 = bind(s2, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr));
                if (b1 == 0 && b2 == 0) lanDualBindOk = 1;

                DWORD rcvTimeout = 600;
                setsockopt(s1, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcvTimeout), sizeof(rcvTimeout));
                setsockopt(s2, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcvTimeout), sizeof(rcvTimeout));
                BOOL bcastOpt = TRUE;
                setsockopt(tx, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcastOpt), sizeof(bcastOpt));

                // Envia para o broadcast da sub-rede 192.168.254.255 -> o hook espelha para 127.0.0.1:48912!
                sockaddr_in bcastDst{};
                bcastDst.sin_family      = AF_INET;
                bcastDst.sin_addr.s_addr = inet_addr("192.168.254.255");
                bcastDst.sin_port        = htons(kTestLanPort);
                const char* msg = "SF_LAN_MIRROR_TEST";
                sendto(tx, msg, static_cast<int>(strlen(msg)), 0,
                       reinterpret_cast<const sockaddr*>(&bcastDst), sizeof(bcastDst));

                char rxBuf[64]{};
                int n = recvfrom(s1, rxBuf, sizeof(rxBuf) - 1, 0, nullptr, nullptr);
                if (n <= 0) n = recvfrom(s2, rxBuf, sizeof(rxBuf) - 1, 0, nullptr, nullptr);
                if (n > 0 && std::string(rxBuf, static_cast<size_t>(n)) == "SF_LAN_MIRROR_TEST") {
                    lanBcastMirrorOk = 1;
                }
            }
            if (tx != INVALID_SOCKET) closesocket(tx);
            if (s2 != INVALID_SOCKET) closesocket(s2);
            if (s1 != INVALID_SOCKET) closesocket(s1);

            // Checagem de regressão para Sons Of The Forest / P2P do gbe_fork:
            // A faixa de listen ports do emulador do Steam (47584..47615) NÃO PODE receber SO_REUSEADDR forçado, para que o gbe_fork receba
            // WSAEADDRINUSE (10048) e mova cada instância/SteamGameServer para a sua própria porta UDP exclusiva!
            SOCKET st1 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            SOCKET st2 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (st1 != INVALID_SOCKET && st2 != INVALID_SOCKET) {
                sockaddr_in stAddr{};
                stAddr.sin_family      = AF_INET;
                stAddr.sin_addr.s_addr = htonl(INADDR_ANY);
                stAddr.sin_port        = htons(47584);
                const int sb1 = bind(st1, reinterpret_cast<const sockaddr*>(&stAddr), sizeof(stAddr));
                const int sb2 = bind(st2, reinterpret_cast<const sockaddr*>(&stAddr), sizeof(stAddr));
                const int sb2Err = (sb2 != 0) ? WSAGetLastError() : 0;
                if (sb1 == 0 && sb2 != 0 && sb2Err == WSAEADDRINUSE) {
                    steamPortExclOk = 1;
                }
            }
            if (st2 != INVALID_SOCKET) closesocket(st2);
            if (st1 != INVALID_SOCKET) closesocket(st1);
            WSACleanup();
        }
    }

    std::ofstream ofs(std::filesystem::path(outFile), std::ios::binary | std::ios::trunc);
    ofs << "LOCAL_LOW=" << localLowUtf8 << "\n";
    ofs << "XINPUT_RC0=" << rc0 << "\n";
    ofs << "XINPUT_RC1=" << rc1 << "\n";
    ofs << "WINRT_HR=" << static_cast<unsigned long>(winrtHr) << "\n";
    ofs << "VISIBLE_HID_GAMEPADS=" << visibleHidGamepads << "\n";
    ofs << "FIRST_HID_NAME=" << firstVisibleHidName << "\n";
    ofs << "BLOCKED_OPEN_DENIED=" << blockedOpenDenied << "\n";
    ofs << "ORIG_WNDPROC_FOCUS_LOSS=" << g_sawFocusLossInOrigWndProc.load() << "\n";
    ofs << "FAKE_FOCUS_MATCH=" << fakeFocusMatch << "\n";
    ofs << "CLAMPED_W=" << clampedWidth << "\n";
    ofs << "CLAMPED_H=" << clampedHeight << "\n";
    ofs << "IS_TOPMOST=" << isTopmost << "\n";
    ofs << "VIRT_STEAM_CLIENT64=" << virtSteamClient64 << "\n";
    ofs << "VIRT_STEAM_PID_MATCH=" << (virtPid == GetCurrentProcessId() ? 1 : 0) << "\n";
    ofs << "VIRT_ACTIVE_USER=" << virtActiveUser << "\n";
    ofs << "VIRT_UNIVERSE=" << virtUniverse << "\n";
    ofs << "SM_CX=" << smCx << "\n";
    ofs << "SM_CY=" << smCy << "\n";
    ofs << "SPI_WA=" << spiWa.left << "," << spiWa.top << "," << (spiWa.right - spiWa.left) << "x" << (spiWa.bottom - spiWa.top) << "\n";
    ofs << "DM_CUR=" << (gotCurDm ? (std::to_string(dmCur.dmPelsWidth) + "x" + std::to_string(dmCur.dmPelsHeight)) : "FAIL") << "\n";
    ofs << "DM_MODE0=" << (gotMode0 ? (std::to_string(dm0.dmPelsWidth) + "x" + std::to_string(dm0.dmPelsHeight)) : "FAIL") << "\n";
    ofs << "DM_ENUM_COUNT=" << enumModesCount << "\n";
    ofs << "MON_INFO=" << (gotMonInfo ? (std::to_string(mi.rcMonitor.left) + "," + std::to_string(mi.rcMonitor.top) + "," +
                                         std::to_string(mi.rcMonitor.right - mi.rcMonitor.left) + "x" +
                                         std::to_string(mi.rcMonitor.bottom - mi.rcMonitor.top)) : "FAIL") << "\n";
    ofs << "PHOTON_DNS_A=" << photonDnsA << "\n";
    ofs << "PHOTON_DNS_W=" << photonDnsW << "\n";
    ofs << "KBM_BLOCKED_OK=" << kbmBlockedOk << "\n";
    ofs << "KBM_UNLOCKED_OK=" << kbmUnlockedOk << "\n";
    ofs << "MUTEX_ISO_NEW_OK=" << mutexIsoNewOk << "\n";
    ofs << "MUTEX_ISO_SAME_A_OK=" << mutexIsoSameAOk << "\n";
    ofs << "MUTEX_ALLOWLIST_OK=" << mutexAllowlistOk << "\n";
    ofs << "GAME_REG_WRITE_OK=" << gameRegWriteOk << "\n";
    ofs << "WINMM_JOY_COUNT=" << winmmJoyCount << "\n";
    ofs << "DXGI_FACTORY_OK=" << dxgiFactoryOk << "\n";
    ofs << "LAN_DUAL_BIND_OK=" << lanDualBindOk << "\n";
    ofs << "LAN_BCAST_MIRROR_OK=" << lanBcastMirrorOk << "\n";
    ofs << "STEAM_PORT_EXCL_OK=" << steamPortExclOk << "\n";
    ofs << "MINIMIZE_OK=" << minimizeOk << "\n";
    ofs << "RESTORE_CLAMP_OK=" << restoreClampOk << "\n";
    ofs << "NV_PBUF_REJECT_OK=" << nvPbufRejectOk << "\n";
    ofs << "MAX_BLOCK_OK=" << maxBlockOk << "\n";
    ofs.close();

    return 0;
}
