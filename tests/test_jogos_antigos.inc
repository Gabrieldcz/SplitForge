// Jogos antigos e mais jogos (11/12): suporte a jogos de 32 bits, Direct3D 9 e engines antigas.
// Incluído por test_main.cpp antes de main(): usa SF_CHECK e g_passed/g_failed.

#include "core/launcher/injector.hpp"
#include <psapi.h>
#include "core/launcher/preflight.hpp"
#include "hook/hook_logic.hpp"
#include <d3d9.h>
#include <iterator>
#include <map>

namespace antigos_detail {

fs::path pasta_wow64() {
    wchar_t buf[MAX_PATH]{};
    const UINT n = GetSystemWow64DirectoryW(buf, MAX_PATH);
    return (n > 0 && n < MAX_PATH) ? fs::path(buf) : fs::path();
}

bool modulo32_carregado(HANDLE h, const std::wstring& nomeMinusculo, uint32_t& base) {
    std::vector<HMODULE> mods(1024);
    DWORD needed = 0;
    if (!EnumProcessModulesEx(h, mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed,
                              LIST_MODULES_32BIT)) {
        return false;
    }
    const size_t n = std::min(mods.size(), static_cast<size_t>(needed / sizeof(HMODULE)));
    wchar_t nome[MAX_PATH]{};
    for (size_t i = 0; i < n; ++i) {
        if (GetModuleBaseNameW(h, mods[i], nome, MAX_PATH) > 0 && sf::to_lower_wide(nome) == nomeMinusculo) {
            base = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(mods[i]));
            return true;
        }
    }
    return false;
}

// Jogos de 32 bits (quase todos os anteriores a ~2012) ficavam sem hook: a DLL de 64 bits não entra num processo
// de 32 bits, e o injetor pegava o LoadLibraryW do kernel32 de 64 bits. Agora ele lê as exportações direto do
// arquivo e carrega a DLL pelo LdrLoadDll do ntdll de 32 bits, que já existe no jogo recém-criado e suspenso.
void injecao_em_processo_32_bits(const fs::path&) {
    // Tabela de exportação lida do arquivo bate com o GetProcAddress
    wchar_t sys[MAX_PATH]{};
    GetSystemDirectoryW(sys, MAX_PATH);
    uint32_t rva = 0;
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    const bool okK32 = sf::pe_export_rva(fs::path(sys) / L"kernel32.dll", "GetTickCount64", rva);
    const auto esperado = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(GetProcAddress(k32, "GetTickCount64")) -
                                                reinterpret_cast<uintptr_t>(k32));
    SF_CHECK(okK32 && rva == esperado, "antigos: exportação lida do PE de 64 bits bate com o GetProcAddress");

    const fs::path wow = pasta_wow64();
    if (wow.empty()) {
        std::cout << "[INFO] antigos: Windows sem WOW64, teste de 32 bits pulado\n";
        return;
    }
    uint32_t rvaLdr = 0;
    SF_CHECK(sf::pe_export_rva(wow / L"ntdll.dll", "LdrLoadDll", rvaLdr) && rvaLdr != 0,
             "antigos: exportação lida do PE de 32 bits (ntdll!LdrLoadDll)");
    uint32_t lixo = 0;
    SF_CHECK(!sf::pe_export_rva(wow / L"ntdll.dll", "NaoExisteEssaFuncao", lixo), "antigos: exportação inexistente falha");

    SF_CHECK(!sf::is_wow64_target(GetCurrentProcess()), "antigos: o próprio teste (64 bits) não é WOW64");

    // Processo de 32 bits recém-criado e suspenso, como o SplitForge faz com o jogo
    std::wstring cmd = L"\"" + (wow / L"cmd.exe").wstring() + L"\" /c exit";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr,
                        nullptr, &si, &pi)) {
        SF_CHECK(false, "antigos: criar cmd.exe de 32 bits suspenso");
        return;
    }
    SF_CHECK(sf::is_wow64_target(pi.hProcess), "antigos: cmd.exe do SysWOW64 é reconhecido como 32 bits");

    uint32_t base = 0;
    std::string err;
    const bool carregou = sf::load_library_wow64(pi.hProcess, wow / L"msimg32.dll", base, &err);
    SF_CHECK(carregou && base != 0, "antigos: DLL de 32 bits carregada no processo suspenso (" + err + ")");
    uint32_t baseVista = 0;
    SF_CHECK(modulo32_carregado(pi.hProcess, L"msimg32.dll", baseVista) && baseVista == base,
             "antigos: a DLL aparece na lista de módulos de 32 bits do alvo, na base informada");
    TerminateProcess(pi.hProcess, 0);
    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    const fs::path h64 = fs::path(L"C:\\x\\splitforge_hook64.dll");
    SF_CHECK(sf::hook_dll_for_arch(h64, true) == fs::path(L"C:\\x\\splitforge_hook32.dll"),
             "antigos: jogo de 32 bits usa a splitforge_hook32.dll ao lado");
    SF_CHECK(sf::hook_dll_for_arch(h64, false) == h64, "antigos: jogo de 64 bits continua com a de 64");
}

// Com a splitforge_hook32.dll ao lado, o jogo de 32 bits deixa de ser bloqueado com 2+ jogadores: o pré-teste e a
// sessão escolhem a DLL pela arquitetura do executável.
void jogo_32_bits_aceito_com_hook32(const fs::path& root) {
    const fs::path app = root / L"app32";
    fs::create_directories(app);
    const fs::path h64 = app / L"splitforge_hook64.dll";
    const fs::path h32 = app / L"splitforge_hook32.dll";
    write_minimal_pe_exe(h64, true);
    const fs::path jogo = root / L"Velho32";
    write_minimal_pe_exe(jogo / L"Velho.exe", false);

    SF_CHECK(sf::hook_dll_for_target(h64, sf::PeArch::X64) == h64, "antigos: x64 usa a hook64");
    SF_CHECK(sf::hook_dll_for_target(h64, sf::PeArch::X86).empty(), "antigos: x86 sem hook32 ao lado não tem hook");

    sf::GameEntry g;
    g.id             = "velho32";
    g.name           = "Velho 32";
    g.installDir     = jogo;
    g.executablePath = jogo / L"Velho.exe";
    sf::GameProfile p;
    p.id            = "velho32";
    p.checkFirewall = false;
    sf::AppSettings set;
    auto acha = [](const sf::PreflightReport& r, const char* trecho) {
        for (const auto& it : r.items) {
            if (it.detail.find(trecho) != std::string::npos || it.title.find(trecho) != std::string::npos) return true;
        }
        return false;
    };
    const auto semDll = sf::PreflightChecker::run_checks(g, p, set, h64, 2, false);
    SF_CHECK(semDll.hasBlockers() && acha(semDll, "splitforge_hook32.dll"),
             "antigos: sem a hook32, o bloqueio diz qual arquivo falta");

    write_minimal_pe_exe(h32, false);
    SF_CHECK(sf::hook_dll_for_target(h64, sf::PeArch::X86) == h32, "antigos: x86 usa a hook32 ao lado");
    const auto comDll = sf::PreflightChecker::run_checks(g, p, set, h64, 2, false);
    SF_CHECK(!comDll.hasBlockers(), "antigos: com a hook32, jogo de 32 bits com 2 jogadores passa no pré-teste");
    SF_CHECK(acha(comDll, "(x86)"), "antigos: pré-teste mostra o jogo como x86 com hook");
}

// Em 32 bits o user32 não exporta SetWindowLongPtrW/GetWindowLongPtrW (são macros para SetWindowLongW): sem
// ajuste, a DLL de 32 bits não instalaria o subclass de foco nem a proteção da WndProc.
void nomes_de_api_existem_em_32_bits(const fs::path&) {
    namespace hl = sf::hook::logic;
    wchar_t sys[MAX_PATH]{};
    GetSystemDirectoryW(sys, MAX_PATH);
    const fs::path wow = pasta_wow64();
    for (int set = 0; set < 2; ++set) {
        for (int ansi = 0; ansi < 2; ++ansi) {
            uint32_t rva = 0;
            const char* n64 = hl::window_long_export(true, set, ansi);
            SF_CHECK(sf::pe_export_rva(fs::path(sys) / L"user32.dll", n64, rva), std::string("antigos: ") + n64 + " existe no user32 de 64 bits");
            if (wow.empty()) continue;
            const char* n32 = hl::window_long_export(false, set, ansi);
            SF_CHECK(sf::pe_export_rva(wow / L"user32.dll", n32, rva), std::string("antigos: ") + n32 + " existe no user32 de 32 bits");
        }
    }
}

// Jogos Direct3D 9 e 8 (Half-Life 2 a GTA San Andreas, a maioria até ~2012) pedem tela cheia exclusiva: a tela
// pisca, a resolução do monitor muda e só uma cópia do jogo aparece. O hook troca o pedido por janela.
struct PresentParams8 {  // mesmo formato do D3DPRESENT_PARAMETERS do d3d8.h (não dá para incluir d3d8.h junto do d3d9.h)
    UINT BackBufferWidth, BackBufferHeight;
    DWORD BackBufferFormat;
    UINT BackBufferCount;
    DWORD MultiSampleType, SwapEffect;
    HWND hDeviceWindow;
    BOOL Windowed, EnableAutoDepthStencil;
    DWORD AutoDepthStencilFormat, Flags;
    UINT FullScreen_RefreshRateInHz, FullScreen_PresentationInterval;
};

void direct3d9_tela_cheia_vira_janela(const fs::path&) {
    namespace hl = sf::hook::logic;
    D3DPRESENT_PARAMETERS pp{};
    pp.BackBufferWidth            = 1920;
    pp.BackBufferHeight           = 1080;
    pp.Windowed                   = FALSE;
    pp.FullScreen_RefreshRateInHz = 144;
    pp.PresentationInterval       = D3DPRESENT_INTERVAL_TWO;  // só vale em tela cheia
    SF_CHECK(hl::force_windowed_present_params(pp), "antigos: D3D9 em tela cheia é alterado");
    SF_CHECK(pp.Windowed == TRUE && pp.FullScreen_RefreshRateInHz == 0, "antigos: D3D9 vira janela sem taxa de tela cheia");
    SF_CHECK(pp.PresentationInterval == D3DPRESENT_INTERVAL_ONE, "antigos: D3D9 em janela usa um intervalo válido (ONE)");
    SF_CHECK(pp.BackBufferWidth == 1920 && pp.BackBufferHeight == 1080, "antigos: D3D9 mantém a resolução que o jogo pediu");
    D3DPRESENT_PARAMETERS imediato = pp;
    imediato.Windowed             = FALSE;
    imediato.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    hl::force_windowed_present_params(imediato);
    SF_CHECK(imediato.PresentationInterval == D3DPRESENT_INTERVAL_IMMEDIATE, "antigos: D3D9 sem vsync continua sem vsync");
    SF_CHECK(!hl::force_windowed_present_params(pp), "antigos: D3D9 já em janela não é mexido");

    PresentParams8 p8{};
    p8.Windowed                        = FALSE;
    p8.FullScreen_RefreshRateInHz      = 60;
    p8.FullScreen_PresentationInterval = 1;
    SF_CHECK(hl::force_windowed_present_params(p8) && p8.Windowed && p8.FullScreen_RefreshRateInHz == 0 &&
                 p8.FullScreen_PresentationInterval == 0,
             "antigos: D3D8 vira janela (intervalo de tela cheia volta ao padrão, exigido em janela)");
}

// Prova ao vivo: o hook injetado de verdade num processo troca o pedido de tela cheia do D3D9 e do D3D8 por janela
void direct3d_tela_cheia_prova_ao_vivo(const fs::path& root) {
    wchar_t selfBuf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, selfBuf, MAX_PATH * 2);
    const fs::path binDir   = fs::path(selfBuf).parent_path();
    const fs::path hookDll  = binDir / L"splitforge_hook64.dll";
    const fs::path dummyExe = binDir / L"splitforge_dummy_target.exe";
    const fs::path dir      = root / L"d3d_proof";
    const fs::path outFile  = dir / L"result.txt";
    fs::create_directories(dir / L"logs");

    std::wstring cmd = L"\"" + dummyExe.wstring() + L"\" --d3d-fullscreen-proof \"" + outFile.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(dummyExe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW,
                        nullptr, dir.c_str(), &si, &pi)) {
        SF_CHECK(false, "antigos: abrir o alvo de teste suspenso para a prova do D3D");
        return;
    }
    const std::wstring shmName = sf::make_shared_mem_name(pi.dwProcessId);
    HANDLE hShm = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(sf::HookConfig), shmName.c_str());
    auto* cfg = hShm ? reinterpret_cast<sf::HookConfig*>(MapViewOfFile(hShm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(sf::HookConfig)))
                     : nullptr;
    LONG blocks = 0;
    if (cfg) {
        std::memset(static_cast<void*>(cfg), 0, sizeof(sf::HookConfig));
        cfg->magic       = sf::kIpcMagic;
        cfg->version     = sf::kIpcVersion;
        cfg->structSize  = sizeof(sf::HookConfig);
        cfg->flags       = sf::HookFlag_DxgiNoFullscreen;
        cfg->hostPid     = GetCurrentProcessId();
        cfg->targetPid   = pi.dwProcessId;
        cfg->playerCount = 2;
        cfg->targetRect  = {0, 0, 640, 480};
        sf::safe_wcscpy(cfg->logDir, sf::kMaxPathBuf, (dir / L"logs").wstring());
        std::string err;
        SF_CHECK(sf::inject_hook_dll_suspended(pi.hProcess, pi.dwProcessId, hookDll, cfg, &err),
                 "antigos: hook injetado no alvo da prova do D3D (" + err + ")");
        ResumeThread(pi.hThread);
        if (WaitForSingleObject(pi.hProcess, 15000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
        blocks = cfg->dxgiFullscreenBlocks;
        UnmapViewOfFile(cfg);
    } else {
        TerminateProcess(pi.hProcess, 1);
    }
    if (hShm) CloseHandle(hShm);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    std::map<std::string, std::string> kv;
    std::ifstream ifs(outFile);
    std::string line;
    while (std::getline(ifs, line)) {
        const auto eq = line.find('=');
        if (eq != std::string::npos) kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
    SF_CHECK(kv["D3D9_CREATED"] == "1" && kv["D3D9_WINDOWED"] == "1" && kv["D3D9_REFRESH"] == "0",
             "antigos: ao vivo, o D3D9 do jogo recebeu janela no lugar da tela cheia");
    if (kv["D3D8_CREATED"] == "1") {
        SF_CHECK(kv["D3D8_WINDOWED"] == "1" && kv["D3D8_INTERVAL"] == "0",
                 "antigos: ao vivo, o D3D8 do jogo recebeu janela no lugar da tela cheia");
    } else {
        std::cout << "[INFO] antigos: o D3D8 só existe em 32 bits; a prova dele roda com a splitforge_hook32.dll\n";
    }
    SF_CHECK(blocks >= 1, "antigos: telemetria conta as telas cheias evitadas (" + std::to_string(blocks) + ")");
}

// Mais engines reconhecidas pela pasta do jogo, cada uma com os argumentos de janela certos já no lançamento:
// Unity antigo (até 2017 não havia UnityPlayer.dll), Unreal 3, GoldSrc (Half-Life 1/CS 1.6), id Tech 3 (Quake 3,
// Call of Duty 1/2/4, Jedi Academy), NW.js (RPG Maker MV/MZ: sem pasta de perfil própria a 2ª cópia só focava a 1ª),
// GameMaker, XNA/FNA/MonoGame, Ren'Py e CryEngine.
void mais_engines_detectadas(const fs::path& root) {
    auto jogo = [&](const wchar_t* nome) {
        const fs::path d = root / L"engines" / nome;
        fs::create_directories(d);
        return d;
    };
    auto arquivo = [](const fs::path& p) {
        fs::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << "x";
    };
    auto prof = [](const fs::path& dir, const fs::path& exe) {
        sf::GameEntry g;
        g.id             = "eng";
        g.name           = "Eng";
        g.installDir     = dir;
        g.executablePath = exe;
        g.engineHint     = sf::detect_engine_hint(dir, exe);
        return sf::ProfileManager::make_default_profile_for_game(g);
    };
    auto tem = [](const sf::GameProfile& p, const std::string& trecho) {
        for (const auto& a : p.launchArgs) {
            if (a.find(trecho) != std::string::npos) return true;
        }
        return false;
    };

    // Unity 5 (2015): tudo no .exe, sem UnityPlayer.dll
    const fs::path u = jogo(L"Unity5");
    write_minimal_pe_exe(u / L"Coop.exe", false);
    fs::create_directories(u / L"Coop_Data" / L"Managed");
    arquivo(u / L"Coop_Data" / L"mainData");
    SF_CHECK(sf::detect_engine_hint(u, u / L"Coop.exe") == "unity", "antigos: Unity antigo (sem UnityPlayer.dll) é Unity");
    SF_CHECK(tem(prof(u, u / L"Coop.exe"), "-popupwindow"), "antigos: Unity antigo abre em janela sem borda");

    // Unreal 3: Binaries\Win32\Jogo.exe com a pasta Engine na raiz
    const fs::path ue3 = jogo(L"UE3Game");
    fs::create_directories(ue3 / L"Engine" / L"Config");
    write_minimal_pe_exe(ue3 / L"Binaries" / L"Win32" / L"UDK.exe", false);
    SF_CHECK(sf::detect_engine_hint(ue3, ue3 / L"Binaries" / L"Win32" / L"UDK.exe") == "unreal", "antigos: Unreal 3 é Unreal");
    const fs::path naoUe = jogo(L"NaoUnreal");
    write_minimal_pe_exe(naoUe / L"Binaries" / L"Win64" / L"Jogo.exe", true);
    SF_CHECK(sf::detect_engine_hint(naoUe, naoUe / L"Binaries" / L"Win64" / L"Jogo.exe") == "generic",
             "antigos: pasta Binaries sem Engine na raiz não vira Unreal");

    // GoldSrc
    const fs::path gs = jogo(L"HalfLife");
    write_minimal_pe_exe(gs / L"hl.exe", false);
    arquivo(gs / L"hw.dll");
    fs::create_directories(gs / L"valve");
    SF_CHECK(sf::detect_engine_hint(gs, gs / L"hl.exe") == "goldsrc", "antigos: Half-Life 1 / CS 1.6 é GoldSrc");
    const auto pgs = prof(gs, gs / L"hl.exe");
    SF_CHECK(tem(pgs, "-windowed") && tem(pgs, "{WIDTH}") && tem(pgs, "{CLIENT_PORT}"), "antigos: GoldSrc em janela e porta própria");

    // id Tech 3 (Call of Duty 2: main\iw_00.iwd)
    const fs::path cod = jogo(L"CoD2");
    write_minimal_pe_exe(cod / L"CoD2MP_s.exe", false);
    arquivo(cod / L"main" / L"iw_00.iwd");
    SF_CHECK(sf::detect_engine_hint(cod, cod / L"CoD2MP_s.exe") == "idtech3", "antigos: Call of Duty 2 é id Tech 3");
    const fs::path q3 = jogo(L"Quake3");
    write_minimal_pe_exe(q3 / L"quake3.exe", false);
    arquivo(q3 / L"baseq3" / L"pak0.pk3");
    SF_CHECK(sf::detect_engine_hint(q3, q3 / L"quake3.exe") == "idtech3", "antigos: Quake 3 é id Tech 3");
    const auto pq3 = prof(q3, q3 / L"quake3.exe");
    SF_CHECK(tem(pq3, "r_fullscreen") && tem(pq3, "r_customwidth") && tem(pq3, "{WIDTH}") && tem(pq3, "{HEIGHT}"),
             "antigos: id Tech 3 em janela no tamanho do jogador");

    // NW.js (RPG Maker MV/MZ)
    const fs::path nw = jogo(L"RpgMakerMZ");
    write_minimal_pe_exe(nw / L"Game.exe", true);
    arquivo(nw / L"package.json");
    arquivo(nw / L"nw.dll");
    SF_CHECK(sf::detect_engine_hint(nw, nw / L"Game.exe") == "nwjs", "antigos: RPG Maker MV/MZ é NW.js");
    const auto pnw = prof(nw, nw / L"Game.exe");
    SF_CHECK(tem(pnw, "--user-data-dir=") && tem(pnw, "{PLAYER_NUM}"),
             "antigos: NW.js ganha pasta de perfil por jogador (senão a 2ª cópia só foca a 1ª)");

    // Só identificação (sem argumentos próprios): GameMaker, XNA/FNA/MonoGame, Ren'Py, CryEngine
    const fs::path gm = jogo(L"GameMaker");
    write_minimal_pe_exe(gm / L"Jogo.exe", false);
    arquivo(gm / L"data.win");
    SF_CHECK(sf::detect_engine_hint(gm, gm / L"Jogo.exe") == "gamemaker", "antigos: GameMaker reconhecido (data.win)");
    const fs::path xna = jogo(L"Xna");
    write_minimal_pe_exe(xna / L"Jogo.exe", false);
    arquivo(xna / L"FNA.dll");
    SF_CHECK(sf::detect_engine_hint(xna, xna / L"Jogo.exe") == "xna", "antigos: XNA/FNA/MonoGame reconhecido");
    const fs::path rp = jogo(L"RenPy");
    write_minimal_pe_exe(rp / L"Jogo.exe", true);
    fs::create_directories(rp / L"renpy");
    fs::create_directories(rp / L"game");
    SF_CHECK(sf::detect_engine_hint(rp, rp / L"Jogo.exe") == "renpy", "antigos: Ren'Py reconhecido");
    const fs::path cry = jogo(L"Cry");
    write_minimal_pe_exe(cry / L"Bin64" / L"Crysis.exe", true);
    arquivo(cry / L"Bin64" / L"CrySystem.dll");
    SF_CHECK(sf::detect_engine_hint(cry, cry / L"Bin64" / L"Crysis.exe") == "cryengine", "antigos: CryEngine reconhecido");

    SF_CHECK(sf::engine_display_name("idtech3") == "id Tech 3" && sf::engine_display_name("nwjs") == "NW.js (RPG Maker)" &&
                 sf::engine_display_name("unity") == "Unity" && sf::engine_display_name("generic") == "PC Windows",
             "antigos: nomes de engine legíveis para a tela e o RetroBat");
}

// Roda o alvo de teste com o hook injetado (flags dadas) e devolve o resultado (chave=valor) e o texto do log do hook
struct ProvaHook {
    std::map<std::string, std::string> kv;
    std::string log;
    bool injetou = false;
};
ProvaHook rodar_prova_com_hook(const fs::path& dir, const std::wstring& modo, uint32_t flags, int32_t slot,
                                const wchar_t* exeName = L"splitforge_dummy_target.exe") {
    ProvaHook r;
    wchar_t selfBuf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, selfBuf, MAX_PATH * 2);
    const fs::path binDir   = fs::path(selfBuf).parent_path();
    const fs::path dummyExe = binDir / exeName;
    const fs::path outFile  = dir / L"result.txt";
    const fs::path logDir   = dir / L"logs";
    fs::create_directories(logDir);
    std::wstring cmd = L"\"" + dummyExe.wstring() + L"\" " + modo + L" \"" + outFile.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(dummyExe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW,
                        nullptr, dir.c_str(), &si, &pi)) {
        return r;
    }
    HANDLE hShm = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(sf::HookConfig),
                                     sf::make_shared_mem_name(pi.dwProcessId).c_str());
    auto* cfg = hShm ? reinterpret_cast<sf::HookConfig*>(MapViewOfFile(hShm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(sf::HookConfig)))
                     : nullptr;
    if (cfg) {
        std::memset(static_cast<void*>(cfg), 0, sizeof(sf::HookConfig));
        cfg->magic              = sf::kIpcMagic;
        cfg->version            = sf::kIpcVersion;
        cfg->structSize         = sizeof(sf::HookConfig);
        cfg->flags              = flags;
        cfg->hostPid            = GetCurrentProcessId();
        cfg->targetPid          = pi.dwProcessId;
        cfg->playerCount        = 2;
        cfg->playerIndex        = 1;
        cfg->assignedXInputSlot = slot;
        cfg->targetRect         = {0, 0, 640, 480};
        sf::safe_wcscpy(cfg->instanceName, 64, L"Prova");
        sf::safe_wcscpy(cfg->logDir, sf::kMaxPathBuf, logDir.wstring());
        std::string err;
        r.injetou = sf::inject_hook_dll_suspended(pi.hProcess, pi.dwProcessId, binDir / L"splitforge_hook64.dll", cfg, &err);
        ResumeThread(pi.hThread);
        if (WaitForSingleObject(pi.hProcess, 15000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
        UnmapViewOfFile(cfg);
    } else {
        TerminateProcess(pi.hProcess, 1);
    }
    if (hShm) CloseHandle(hShm);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    std::ifstream ifs(outFile);
    std::string line;
    while (std::getline(ifs, line)) {
        const auto eq = line.find('=');
        if (eq != std::string::npos) r.kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(logDir, ec)) {
        std::ifstream lf(e.path(), std::ios::binary);
        r.log += std::string((std::istreambuf_iterator<char>(lf)), std::istreambuf_iterator<char>());
    }
    return r;
}

// Filtro de controles no DirectInput de jogos antigos: só a vtable do PRIMEIRO objeto DirectInput8 era interceptada
// (se o overlay da Steam criava um Unicode antes, o jogo ANSI ficava sem filtro e todos os controles iam para todos),
// o DirectInput 7 e anteriores (dinput.dll) não eram interceptados, e os tipos de dispositivo do DI7 eram ignorados.
void directinput_antigo_filtrado(const fs::path& root) {
    namespace hl = sf::hook::logic;
    SF_CHECK(hl::di_is_game_controller(0x15) && hl::di_is_game_controller(0x0104 /* DI7 joystick */),
             "antigos: joystick do DirectInput 8 e do 7 contam como controle");
    SF_CHECK(!hl::di_is_game_controller(0x13) && !hl::di_is_game_controller(0x03) && !hl::di_is_game_controller(0x02),
             "antigos: teclado e mouse (DI8 e DI7) não contam como controle");
    SF_CHECK(hl::di_is_keyboard_or_mouse(0x03) && hl::di_is_keyboard_or_mouse(0x02) && hl::di_is_keyboard_or_mouse(0x12),
             "antigos: teclado e mouse do DirectInput 7 reconhecidos");

    const auto r = rodar_prova_com_hook(root / L"dinput_proof", L"--dinput-proof", sf::HookFlag_DirectInputFilter, 0);
    SF_CHECK(r.injetou, "antigos: hook injetado na prova do DirectInput");
    SF_CHECK(r.kv.count("DI8W_ENUM") && r.kv.count("DI8A_ENUM") && r.kv.count("DI7A_ENUM"),
             "antigos: a prova enumerou DirectInput 8 W, 8 A e 7 A");
    SF_CHECK(r.log.find("DirectInput vtable hooked (DI8 W)") != std::string::npos,
             "antigos: vtable do DirectInput8 Unicode interceptada");
    SF_CHECK(r.log.find("DirectInput vtable hooked (DI8 A)") != std::string::npos,
             "antigos: vtable do DirectInput8 ANSI também interceptada (antes só a primeira)");
    SF_CHECK(r.log.find("DirectInput vtable hooked (DI7 A)") != std::string::npos,
             "antigos: DirectInput 7 (dinput.dll) interceptado");
}

// PE de 32 bits mínimo com tabela de importação (uma seção .idata) importando as DLLs dadas
void escrever_pe32_com_importacoes(const fs::path& p, const std::vector<std::string>& dlls) {
    std::vector<uint8_t> d(0x400, 0);
    auto w16 = [&](size_t o, uint16_t v) { std::memcpy(&d[o], &v, 2); };
    auto w32 = [&](size_t o, uint32_t v) { std::memcpy(&d[o], &v, 4); };
    w16(0, 0x5A4D);
    w32(0x3C, 0x40);
    w32(0x40, 0x00004550);
    w16(0x44, 0x014C);  // i386
    w16(0x46, 1);       // 1 seção
    w16(0x54, 0xE0);    // tamanho do cabeçalho opcional
    w16(0x56, 0x0102);
    const size_t opt = 0x58;
    w16(opt, 0x10B);    // PE32
    w32(opt + 16, 0x1000);
    w32(opt + 28, 0x400000);
    w32(opt + 32, 0x1000);
    w32(opt + 36, 0x200);
    w32(opt + 56, 0x2000);
    w32(opt + 60, 0x200);
    w16(opt + 68, 2);
    w32(opt + 92, 16);
    w32(opt + 96 + 8, 0x1000);   // diretório de importação
    w32(opt + 96 + 12, static_cast<uint32_t>((dlls.size() + 1) * 20));
    const size_t sec = opt + 0xE0;
    std::memcpy(&d[sec], ".idata", 6);
    w32(sec + 8, 0x1000);
    w32(sec + 12, 0x1000);
    w32(sec + 16, 0x200);
    w32(sec + 20, 0x200);
    uint32_t nameRva = 0x1100;
    for (size_t i = 0; i < dlls.size(); ++i) {
        const size_t desc = 0x200 + i * 20;
        w32(desc + 12, nameRva);
        w32(desc + 16, 0x10F0);  // FirstThunk apontando para zeros
        std::memcpy(&d[0x200 + (nameRva - 0x1000)], dlls[i].c_str(), dlls[i].size());
        nameRva += static_cast<uint32_t>(dlls[i].size() + 1);
    }
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(d.data()), static_cast<std::streamsize>(d.size()));
}

// Jogos DirectDraw (anos 90 e começo dos 2000) só desenham em tela cheia exclusiva: as cópias brigam pelo monitor.
// O pré-teste reconhece pela tabela de importação e diz o que fazer (um conversor de DirectDraw para janela na
// pasta do jogo); com o conversor (ddraw.dll ao lado do .exe), o aviso some.
void directdraw_avisado_no_pre_teste(const fs::path& root) {
    const fs::path dir = root / L"JogoDDraw";
    escrever_pe32_com_importacoes(dir / L"Velho.exe", {"KERNEL32.dll", "DDRAW.dll", "DINPUT.dll"});
    const auto imps = sf::pe_imported_dlls(dir / L"Velho.exe");
    SF_CHECK(imps.size() == 3 && imps[1] == "ddraw.dll" && imps[2] == "dinput.dll",
             "antigos: importações do .exe lidas em minúsculas (" + std::to_string(imps.size()) + ")");
    SF_CHECK(sf::pe_imported_dlls(root / L"nao_existe.exe").empty(), "antigos: arquivo ausente não tem importações");
    // Executáveis reais do Windows (64 e 32 bits): o cmd.exe importa o ntdll diretamente
    wchar_t sys[MAX_PATH]{};
    GetSystemDirectoryW(sys, MAX_PATH);
    for (const fs::path& real : {fs::path(sys) / L"cmd.exe", pasta_wow64() / L"cmd.exe"}) {
        if (real.parent_path().empty()) continue;
        const auto ri = sf::pe_imported_dlls(real);
        SF_CHECK(std::find(ri.begin(), ri.end(), "ntdll.dll") != ri.end(),
                 "antigos: importações de um .exe real do Windows (" + sf::wide_to_utf8(real.wstring()) + ", " +
                     std::to_string(ri.size()) + " DLLs)");
    }

    sf::GameEntry g;
    g.id             = "ddraw";
    g.name           = "DDraw";
    g.installDir     = dir;
    g.executablePath = dir / L"Velho.exe";
    sf::GameProfile p;
    p.id               = "ddraw";
    p.checkFirewall    = false;
    p.allowWithoutHook = true;
    sf::AppSettings set;
    auto aviso = [&]() {
        for (const auto& it : sf::PreflightChecker::run_checks(g, p, set, root / L"splitforge_hook64.dll", 2, false).items) {
            if (it.title.find("DirectDraw") != std::string::npos) return it.severity == sf::CheckSeverity::Warning;
        }
        return false;
    };
    SF_CHECK(aviso(), "antigos: pré-teste avisa sobre jogo DirectDraw");
    std::ofstream(dir / L"ddraw.dll", std::ios::binary) << "wrapper";
    SF_CHECK(!aviso(), "antigos: com um conversor ddraw.dll na pasta do jogo, o aviso some");
}

// Ponta a ponta em 32 bits: o SplitForge (64 bits) injeta a splitforge_hook32.dll num jogo de 32 bits de verdade
// (o alvo de teste compilado pelo GCC i686) e o hook troca a tela cheia do D3D9 e do D3D8 por janela e filtra o
// DirectInput 8 e o 7. Só roda quando o build tem o GCC i686 (sem ele não há hook32 nem alvo de 32 bits).
void jogo_32_bits_ponta_a_ponta(const fs::path& root) {
    wchar_t selfBuf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, selfBuf, MAX_PATH * 2);
    const fs::path binDir = fs::path(selfBuf).parent_path();
    std::error_code ec;
    if (!fs::exists(binDir / L"splitforge_hook32.dll", ec)) {
        std::cout << "[INFO] antigos: sem splitforge_hook32.dll (build sem GCC i686); prova de ponta a ponta em 32 bits pulada\n";
        return;
    }
    const wchar_t* exe32 = L"splitforge_dummy_target32.exe";
    SF_CHECK(fs::exists(binDir / exe32, ec), "antigos: alvo de teste de 32 bits compilado junto com a hook32");
    SF_CHECK(sf::detect_pe_arch(binDir / exe32) == sf::PeArch::X86, "antigos: o alvo de teste de 32 bits é x86");

    const auto d3d = rodar_prova_com_hook(root / L"e2e32_d3d", L"--d3d-fullscreen-proof", sf::HookFlag_DxgiNoFullscreen, 0, exe32);
    SF_CHECK(d3d.injetou, "antigos: hook32 injetado num processo de 32 bits de verdade");
    SF_CHECK(!d3d.log.empty(),
             "antigos: o log do hook de 32 bits foi gravado");
    auto kv = d3d.kv;
    SF_CHECK(kv["D3D9_CREATED"] == "1" && kv["D3D9_WINDOWED"] == "1" && kv["D3D9_REFRESH"] == "0",
             "antigos: em 32 bits, o D3D9 do jogo recebeu janela no lugar da tela cheia");
    SF_CHECK(kv["D3D8_CREATED"] == "1" && kv["D3D8_WINDOWED"] == "1" && kv["D3D8_INTERVAL"] == "0",
             "antigos: em 32 bits, o D3D8 do jogo recebeu janela no lugar da tela cheia");

    const auto di = rodar_prova_com_hook(root / L"e2e32_di", L"--dinput-proof", sf::HookFlag_DirectInputFilter, 0, exe32);
    SF_CHECK(di.log.find("DirectInput vtable hooked (DI8 A)") != std::string::npos,
             "antigos: em 32 bits, o DirectInput8 ANSI é filtrado");
    SF_CHECK(di.log.find("DirectInput vtable hooked (DI7 A)") != std::string::npos,
             "antigos: em 32 bits, o DirectInput 7 é filtrado");
}

}  // namespace antigos_detail

void test_jogos_antigos(const fs::path& tempRoot) {
    std::cout << "\n--- Jogos antigos e mais jogos ---\n";
    antigos_detail::injecao_em_processo_32_bits(tempRoot);
    antigos_detail::jogo_32_bits_aceito_com_hook32(tempRoot);
    antigos_detail::nomes_de_api_existem_em_32_bits(tempRoot);
    antigos_detail::direct3d9_tela_cheia_vira_janela(tempRoot);
    antigos_detail::direct3d_tela_cheia_prova_ao_vivo(tempRoot);
    antigos_detail::mais_engines_detectadas(tempRoot);
    antigos_detail::directinput_antigo_filtrado(tempRoot);
    antigos_detail::directdraw_avisado_no_pre_teste(tempRoot);
    antigos_detail::jogo_32_bits_ponta_a_ponta(tempRoot);
}
