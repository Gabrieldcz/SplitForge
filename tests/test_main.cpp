#include <winsock2.h>
#include <ws2tcpip.h>

#include "core/diagnostics/logger.hpp"
#include "core/input/device_manager.hpp"
#include "core/launcher/injector.hpp"
#include "core/launcher/preflight.hpp"
#include "core/library/game_art.hpp"
#include "core/library/game_library.hpp"
#include "core/library/vdf_parser.hpp"
#include "core/network/direct_nat.hpp"
#include "core/network/direct_tunnel.hpp"
#include "core/network/lan_network.hpp"
#include "core/patcher/backup_journal.hpp"
#include "core/patcher/config_patcher.hpp"
#include "core/photon/photon_crypto.hpp"
#include "core/photon/photon_protocol.hpp"
#include "core/photon/photon_server.hpp"
#include "core/profile/game_profile.hpp"
#include "core/launcher/cmdline_util.hpp"
#include "core/retrobat/retrobat_sync.hpp"
#include "core/steam_emu/steam_emu_manager.hpp"
#include "core/workspace/workspace_builder.hpp"
#include "shared/ipc_protocol.hpp"
#include "shared/layout_math.hpp"
#include "shared/utf8_util.hpp"

#include <nlohmann/json.hpp>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <list>
#include <memory>
#include <set>
#include <map>
#include <thread>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

namespace {

int g_passed = 0;
int g_failed = 0;

#define SF_CHECK(cond, msg)                                                      \
    do {                                                                         \
        if (cond) {                                                              \
            ++g_passed;                                                          \
        } else {                                                                 \
            ++g_failed;                                                          \
            std::cerr << "[FAIL] " << (msg) << " (" << __FILE__ << ":" << __LINE__ << ")\n"; \
        }                                                                        \
    } while (0)

fs::path get_exe_dir() {
    wchar_t buf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
    return fs::path(buf).parent_path();
}

void write_minimal_pe_exe(const fs::path& p, bool is64 = true, size_t padSize = 1024) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::vector<uint8_t> buf(std::max<size_t>(padSize, 256), 0);
    buf[0] = 'M';
    buf[1] = 'Z';
    const uint32_t peOff = 0x80;
    std::memcpy(buf.data() + 0x3C, &peOff, sizeof(peOff));
    buf[peOff + 0] = 'P';
    buf[peOff + 1] = 'E';
    buf[peOff + 2] = 0;
    buf[peOff + 3] = 0;
    const uint16_t machine = is64 ? IMAGE_FILE_MACHINE_AMD64 : IMAGE_FILE_MACHINE_I386;
    std::memcpy(buf.data() + peOff + 4, &machine, sizeof(machine));
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
}

void test_layout_math_and_xinput() {
    std::cout << "-- Test 1: Layout Math & XInput Remapping --\n";

    std::vector<sf::MonitorInfo> mons;
    sf::MonitorInfo m0;
    m0.index     = 0;
    m0.fullRect  = {0, 0, 2560, 1440};
    m0.workRect  = {0, 0, 2560, 1392};
    m0.isPrimary = true;
    mons.push_back(m0);

    sf::MonitorInfo m1;
    m1.index    = 1;
    m1.fullRect = {2560, 0, 1920, 1080};
    m1.workRect = {2560, 0, 1920, 1040};
    mons.push_back(m1);

    // 2P lado a lado em 2560x1440
    const auto h2 = sf::compute_layout_rects(sf::LayoutPreset::TwoHorizontal, 2, mons, 0, false, 0);
    SF_CHECK(h2.size() == 2, "2P horizontal returns 2 rects");
    SF_CHECK(h2[0].x == 0 && h2[0].y == 0 && h2[0].width == 1280 && h2[0].height == 1440, "P1 is left 1280x1440");
    SF_CHECK(h2[1].x == 1280 && h2[1].y == 0 && h2[1].width == 1280 && h2[1].height == 1440, "P2 is right 1280x1440");
    SF_CHECK(sf::compute_aspect_ratio_string(1280, 1440) == "8:9", "1280x1440 aspect ratio is 8:9");

    // Grade de 4P em 2560x1440
    const auto g4 = sf::compute_layout_rects(sf::LayoutPreset::FourGrid, 4, mons, 0, false, 0);
    SF_CHECK(g4.size() == 4, "4P grid returns 4 rects");
    SF_CHECK(g4[3].x == 1280 && g4[3].y == 720 && g4[3].width == 1280 && g4[3].height == 720, "P4 bottom-right is 1280x720");

    // Vários monitores
    const auto mm = sf::compute_layout_rects(sf::LayoutPreset::MultiMonitor, 2, mons, 0, false, 0);
    SF_CHECK(mm.size() == 2 && mm[0].width == 2560 && mm[1].x == 2560 && mm[1].width == 1920, "Multi-monitor maps P1->Mon0, P2->Mon1");

    // Cálculo de layout com proporção segura, sem cortar menus
    const auto h2_16x9 = sf::compute_layout_rects(sf::LayoutPreset::TwoHorizontal, 2, mons, 0, false, 0, sf::AspectFitMode::Fit16x9);
    SF_CHECK(h2_16x9.size() == 2 && h2_16x9[0].x == 0 && h2_16x9[0].y == 360 && h2_16x9[0].width == 1280 && h2_16x9[0].height == 720,
             "2P Side-by-Side 16:9 Fit centers P1 at 1280x720@0,360 (zero menu clipping)");
    SF_CHECK(h2_16x9[1].x == 1280 && h2_16x9[1].y == 360 && h2_16x9[1].width == 1280 && h2_16x9[1].height == 720,
             "2P Side-by-Side 16:9 Fit centers P2 at 1280x720@1280,360");
    const auto h2_16x10 = sf::compute_layout_rects(sf::LayoutPreset::TwoHorizontal, 2, mons, 0, false, 0, sf::AspectFitMode::Fit16x10);
    SF_CHECK(h2_16x10[0].width == 1280 && h2_16x10[0].height == 800 && h2_16x10[0].y == 320,
             "2P Side-by-Side 16:10 Fit gives Steam Deck 1280x800@0,320");
    const auto v2_21x9 = sf::compute_layout_rects(sf::LayoutPreset::TwoVertical, 2, mons, 0, false, 0, sf::AspectFitMode::Fit21x9);
    SF_CHECK(v2_21x9[0].width == 1680 && v2_21x9[0].height == 720 && v2_21x9[0].x == 440,
             "2P Top/Bottom 21:9 Fit gives ultrawide 1680x720@440,0");
    const auto g4_16x9 = sf::compute_layout_rects(sf::LayoutPreset::FourGrid, 4, mons, 0, false, 0, sf::AspectFitMode::Fit16x9);
    SF_CHECK(g4_16x9[3].x == 1280 && g4_16x9[3].y == 720 && g4_16x9[3].width == 1280 && g4_16x9[3].height == 720,
             "4P Grid 16:9 keeps 100% monitor fill with zero bars");
    SF_CHECK(sf::is_aspect_menu_risky(1280, 1440), "1280x1440 (8:9 portrait) flagged as menu-clipping risk");
    SF_CHECK(sf::is_aspect_menu_risky(2560, 720),  "2560x720 (32:9) flagged as menu-clipping risk");
    SF_CHECK(!sf::is_aspect_menu_risky(1280, 720), "1280x720 (16:9) flagged as menu-safe");
    SF_CHECK(!sf::is_aspect_menu_risky(1280, 800), "1280x800 (16:10) flagged as menu-safe");

    // Lógica pura de remapeamento do XInput
    SF_CHECK(sf::remap_xinput_user_index(0, 0) == 0, "P1 slot 0 maps game index 0 -> 0");
    SF_CHECK(sf::remap_xinput_user_index(1, 0) == -1, "P1 slot 0 hides game index 1");
    SF_CHECK(sf::remap_xinput_user_index(0, 1) == 1, "P2 slot 1 maps game index 0 -> 1");
    SF_CHECK(sf::remap_xinput_user_index(1, 1) == -1, "P2 slot 1 hides game index 1");
    SF_CHECK(sf::remap_xinput_user_index(0, -1) == -1, "KBM slot (-1) hides all XInput indices");
}

void test_vdf_and_steam_parser() {
    std::cout << "-- Test 2: Steam VDF/ACF Parser --\n";

    const std::string sampleVdf = R"(
"libraryfolders"
{
    "0"
    {
        "path" "C:\\Program Files (x86)\\Steam"
    }
    "1"
    {
        "path" "D:\\SteamLibrary"
    }
}
)";
    sf::VdfNode root;
    std::string err;
    SF_CHECK(sf::parse_vdf(sampleVdf, root, &err), "Parse synthetic libraryfolders.vdf");
    const auto* lf = root.find_child_ci("libraryfolders");
    SF_CHECK(lf != nullptr, "Found libraryfolders root child");
    SF_CHECK(lf && lf->find_child_ci("1") && lf->find_child_ci("1")->find_value_ci("path") == std::string("D:\\SteamLibrary"),
             "Extracted escaped D:\\SteamLibrary path");

    // Checagem somente leitura contra o VDF real do Steam, se existir nesta máquina
    const fs::path realVdf = L"C:\\Program Files (x86)\\Steam\\steamapps\\libraryfolders.vdf";
    std::error_code ec;
    if (fs::exists(realVdf, ec)) {
        const auto roots = sf::GameLibrary::parse_library_folders_vdf(realVdf);
        SF_CHECK(!roots.empty(), "Parsed real Steam libraryfolders.vdf on host");
    }
}

void test_json_and_ini_patcher(const fs::path& tempRoot) {
    std::cout << "-- Test 3: Real JSON & INI Config Patcher --\n";

    const fs::path jsonPath = tempRoot / L"SonsGameSettings.cfg";
    {
        std::ofstream ofs(jsonPath);
        ofs << R"JSON({
  "_settings": [
    { "Name": "Graphics.ShadowQuality", "SettingType": 3, "StringValue": "Ultra" },
    { "Name": "Display.Resolution", "SettingType": 3, "StringValue": "2560 x 1440 (16:9)" }
  ],
  "name": "SonsGameSettings_customInstance"
})JSON";
    }

    sf::TemplateVars tv;
    tv.width       = 1280;
    tv.height      = 1440;
    tv.playerIndex = 1;
    tv.playerName  = "Player2";

    sf::PatchOperation opUpdate;
    opUpdate.arrayPath  = "_settings";
    opUpdate.matchKey   = "Name";
    opUpdate.matchValue = "Display.Resolution";
    opUpdate.setFields  = {{"SettingType", 3}, {"StringValue", "{WIDTH} x {HEIGHT} ({ASPECT})"}};

    sf::PatchOperation opInsert;
    opInsert.arrayPath  = "_settings";
    opInsert.matchKey   = "Name";
    opInsert.matchValue = "Display.Fullscreen";
    opInsert.setFields  = {{"SettingType", 3}, {"StringValue", "Windowed"}};

    sf::PatchOperation opDot;
    opDot.path  = "custom.slot";
    opDot.value = "{PLAYER_NUM}";

    std::string err;
    SF_CHECK(sf::ConfigPatcher::patch_json_file(jsonPath, {opUpdate, opInsert, opDot}, tv, &err),
             "Patch JSON array-match and dot-path");

    std::ifstream ifs(jsonPath);
    auto parsed = nlohmann::json::parse(ifs);
    SF_CHECK(parsed["_settings"].size() == 3, "Preserved ShadowQuality, updated Resolution, inserted Fullscreen");
    SF_CHECK(parsed["_settings"][0]["StringValue"] == "Ultra", "Untouched entry preserved");
    SF_CHECK(parsed["_settings"][1]["StringValue"] == "1280 x 1440 (8:9)", "Resolution patched with computed 8:9 aspect");
    SF_CHECK(parsed["_settings"][2]["Name"] == "Display.Fullscreen" && parsed["_settings"][2]["StringValue"] == "Windowed",
             "Inserted missing array entry cleanly");
    SF_CHECK(parsed["custom"]["slot"] == "2", "Dot-path created nested object");

    // Patcher de INI preservando comentários e chaves não tocadas
    const fs::path iniPath = tempRoot / L"engine.ini";
    {
        std::ofstream ofs(iniPath);
        ofs << "; Engine settings\r\n"
               "[Display]\r\n"
               "Width=2560\r\n"
               "VSync=1\r\n";
    }

    sf::PatchOperation iniW, iniH, iniNewSec;
    iniW.section = "Display"; iniW.key = "Width";  iniW.iniValue = "{WIDTH}";
    iniH.section = "Display"; iniH.key = "Height"; iniH.iniValue = "{HEIGHT}";
    iniNewSec.section = "Network"; iniNewSec.key = "Player"; iniNewSec.iniValue = "{PLAYER_NAME}";

    SF_CHECK(sf::ConfigPatcher::patch_ini_file(iniPath, {iniW, iniH, iniNewSec}, tv, &err), "Patch INI file");
    std::ifstream iniIn(iniPath);
    std::ostringstream oss;
    oss << iniIn.rdbuf();
    const std::string iniText = oss.str();
    SF_CHECK(iniText.find("; Engine settings") != std::string::npos, "INI comment preserved");
    SF_CHECK(iniText.find("Width=1280") != std::string::npos, "INI existing key updated");
    SF_CHECK(iniText.find("VSync=1") != std::string::npos, "INI untouched key preserved");
    SF_CHECK(iniText.find("Height=1440") != std::string::npos, "INI new key inserted in section");
    SF_CHECK(iniText.find("[Network]") != std::string::npos && iniText.find("Player=Player2") != std::string::npos,
             "INI new section appended cleanly");
}

void test_backup_journal_and_guardrails(const fs::path& tempRoot) {
    std::cout << "-- Test 4: Transactional BackupJournal & HKCU Guardrails --\n";

    SF_CHECK(!sf::BackupJournal::is_safe_hkcu_subkey("Software\\Valve\\Steam"), "Blocks HKCU\\Software\\Valve\\Steam");
    SF_CHECK(!sf::BackupJournal::is_safe_hkcu_subkey("Software\\Microsoft\\Windows\\CurrentVersion\\Run"), "Blocks HKCU\\Software\\Microsoft");
    SF_CHECK(sf::BackupJournal::is_safe_hkcu_subkey("Software\\Endnight\\SonsOfTheForest"), "Allows per-game vendor subkey");

    const fs::path journalDir = tempRoot / L"journals";
    const fs::path hostCfg    = tempRoot / L"host_config.txt";
    {
        std::ofstream ofs(hostCfg);
        ofs << "ORIGINAL_DATA_123";
    }

    auto journalPtr = std::make_unique<sf::BackupJournal>(journalDir);
    sf::BackupJournal& journal = *journalPtr;
    journal.init_session("unit_test");
    std::string err;
    SF_CHECK(journal.record_file(hostCfg, &err), "Record host file backup");

    {
        std::ofstream ofs(hostCfg, std::ios::trunc);
        ofs << "MUTATED_SESSION_DATA";
    }

    // Testa backup + restauração segura de uma chave HKCU de rascunho (limpa por completo)
    const std::string scratchKey = "Software\\SplitForgeTestOnly\\UnitTest";
    sf::PatchOperation regOp;
    regOp.regValueName = "TestWidth";
    regOp.regValueType = "dword";
    regOp.regValue     = "1280";
    sf::TemplateVars tv;
    SF_CHECK(sf::ConfigPatcher::patch_hkcu_registry(scratchKey, {regOp}, tv, journal, &err), "Patch safe scratch HKCU key");

    // Simula a recuperação a partir do journal em disco (como depois de um crash: o processo que
    // segurava a sessão morreu, então o active.lock foi liberado)
    journalPtr.reset();
    const int recovered = sf::BackupJournal::recover_pending_journals(journalDir);
    SF_CHECK(recovered == 1, "Recovered 1 pending journal from disk");

    std::ifstream ifs(hostCfg);
    std::string restored;
    std::getline(ifs, restored);
    SF_CHECK(restored == "ORIGINAL_DATA_123", "Host file content restored identically");

    // Verifica que o valor HKCU de rascunho foi apagado (não existia antes) e apaga a chave de teste
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\SplitForgeTestOnly\\UnitTest", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        DWORD sz = 0;
        const LONG rc = RegQueryValueExW(hKey, L"TestWidth", nullptr, nullptr, nullptr, &sz);
        SF_CHECK(rc == ERROR_FILE_NOT_FOUND, "Scratch HKCU value cleanly removed on restore");
        RegCloseKey(hKey);
    }
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\SplitForgeTestOnly");
}

void test_ntfs_workspace_and_safe_cleanup(const fs::path& tempRoot) {
    std::cout << "-- Test 5: NTFS Junction/Hardlink Workspace & Safe Cleanup --\n";

    const fs::path mockGameDir = tempRoot / L"MockGame";
    const fs::path assetsDir   = mockGameDir / L"HeavyAssets";
    const fs::path pluginsDir  = mockGameDir / L"Plugins";
    fs::create_directories(assetsDir);
    fs::create_directories(pluginsDir);

    const fs::path sentinelAsset = assetsDir / L"huge_pak.bin";
    const fs::path gameExe       = mockGameDir / L"MockGame.exe";
    const fs::path steamApi      = pluginsDir / L"steam_api64.dll";
    { std::ofstream(sentinelAsset) << "DO_NOT_DELETE_ME_ASSET"; }
    { std::ofstream(gameExe) << "MOCK_EXE_BYTES"; }
    { std::ofstream(steamApi) << "ORIG_STEAM_API"; }

    sf::GameProfile prof;
    prof.id = "mock_game";
    prof.workspace.copyFiles = {"Plugins/steam_api64.dll"};

    const fs::path wsRoot = tempRoot / L"Instances";
    sf::InstanceWorkspace ws;
    std::string err;
    SF_CHECK(sf::WorkspaceBuilder::build_instance_workspace(mockGameDir, gameExe, prof, wsRoot, 0, ws, &err),
             "Build isolated workspace via junctions + hardlinks");
    SF_CHECK(ws.junctionsCreated >= 1, "Created NTFS directory junction for HeavyAssets");
    SF_CHECK(ws.hardlinksCreated >= 1, "Created NTFS hardlink for MockGame.exe");
    SF_CHECK(ws.filesCopied >= 1, "Copied mutable Plugins/steam_api64.dll");
    SF_CHECK(fs::exists(ws.gameLinkDir / L"HeavyAssets" / L"huge_pak.bin"), "Junction exposes original HeavyAssets");

    // Altera a steam_api64.dll copiada no workspace e verifica que a original continua intacta
    { std::ofstream(ws.gameLinkDir / L"Plugins" / L"steam_api64.dll", std::ios::trunc) << "GOLDBERG_EMU"; }
    std::string origApiContent;
    { std::ifstream(steamApi) >> origApiContent; }
    SF_CHECK(origApiContent == "ORIG_STEAM_API", "Mutating workspace copy did NOT touch original game file");

    // Grava um save falso de jogador dentro de _profile e faz a limpeza com keepPlayerSaves=true
    const fs::path playerSave = ws.localAppDataLowDir / L"save1.dat";
    { std::ofstream(playerSave) << "PLAYER1_PROGRESS"; }

    SF_CHECK(sf::WorkspaceBuilder::cleanup_workspace(ws, true, &err), "Cleanup workspace keeping player saves");
    SF_CHECK(!fs::exists(ws.gameLinkDir), "Ephemeral game junction/hardlink dir removed");
    SF_CHECK(fs::exists(playerSave), "Player save preserved after cleanup");
    SF_CHECK(fs::exists(sentinelAsset), "CRITICAL: Original HeavyAssets/huge_pak.bin UNTOUCHED after junction cleanup!");
    SF_CHECK(fs::exists(gameExe), "Original MockGame.exe UNTOUCHED after hardlink cleanup");
}

void test_live_dll_injection_and_hooks(const fs::path& tempRoot) {
    std::cout << "-- Test 6: Live Suspended Injection & Full v2 Hook Verification (splitforge_hook64.dll) --\n";

    const fs::path exeDir   = get_exe_dir();
    const fs::path hookDll  = exeDir / L"splitforge_hook64.dll";
    const fs::path dummyExe = exeDir / L"splitforge_dummy_target.exe";
    SF_CHECK(fs::exists(hookDll),  "splitforge_hook64.dll exists next to test binary");
    SF_CHECK(fs::exists(dummyExe), "splitforge_dummy_target.exe exists next to test binary");
    if (!fs::exists(hookDll) || !fs::exists(dummyExe)) return;

    // Enumera os gamepads HID reais conectados neste host para testar o isolamento com controles de verdade!
    sf::DeviceManager devMgr;
    const auto hostGamepads = devMgr.enumerate_hid_gamepads();
    std::cout << "  Detected " << hostGamepads.size() << " real HID gamepad(s) on host:\n";
    for (const auto& gp : hostGamepads) {
        std::cout << "    - " << gp.productName << " (IG=" << gp.igIndex << ", " << sf::wide_to_utf8(gp.devicePath) << ")\n";
    }

    const std::wstring allowedHid = (hostGamepads.size() >= 2) ? hostGamepads[1].devicePath
                                                               : (hostGamepads.empty() ? L"" : hostGamepads[0].devicePath);
    const std::wstring blockedHid = (hostGamepads.size() >= 2) ? hostGamepads[0].devicePath : L"";

    const fs::path resultFile   = tempRoot / L"dummy_result.txt";
    const fs::path isoLocalLow  = tempRoot / L"iso_profile" / L"LocalLow";
    const fs::path logDir       = tempRoot / L"hook_logs";
    fs::create_directories(isoLocalLow);
    fs::create_directories(logDir);

    std::wstring cmdLine = L"\"" + dummyExe.wstring() + L"\" \"" + resultFile.wstring() + L"\"";
    if (!blockedHid.empty()) {
        cmdLine += L" \"" + blockedHid + L"\"";
    }
    std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
    cmdBuf.push_back(L'\0');

    // Segura mutexes do host para provar que o MutexIsolate isola os mutexes do jogo sem tocar em Local\SplitForge_*
    HANDLE hHostGameMutex = CreateMutexW(nullptr, FALSE, L"SplitForgeDummySingleInstMutex");
    HANDLE hHostProtMutex = CreateMutexW(nullptr, FALSE, L"Local\\SplitForge_ProtectedCheck");
    // Garante um estado limpo do HKCU antes do teste
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\SplitForge\\VirtualReg\\unit_test_game");
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\SplitForgeDummyVendor");

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const BOOL launched = CreateProcessW(
        dummyExe.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE,
        CREATE_SUSPENDED, nullptr, exeDir.c_str(), &si, &pi);
    SF_CHECK(launched != FALSE, "Launched dummy target process CREATE_SUSPENDED");
    if (!launched) {
        if (hHostGameMutex) CloseHandle(hHostGameMutex);
        if (hHostProtMutex) CloseHandle(hHostProtMutex);
        return;
    }

    const std::wstring shmName = sf::make_shared_mem_name(pi.dwProcessId);
    HANDLE hShm = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(sf::HookConfig), shmName.c_str());
    auto* cfg = hShm ? reinterpret_cast<sf::HookConfig*>(MapViewOfFile(hShm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(sf::HookConfig))) : nullptr;
    SF_CHECK(cfg != nullptr, "Mapped HookConfig shared memory");

    if (cfg) {
        std::memset(static_cast<void*>(cfg), 0, sizeof(sf::HookConfig));
        cfg->magic              = sf::kIpcMagic;
        cfg->version            = sf::kIpcVersion;
        cfg->structSize         = sizeof(sf::HookConfig);
        cfg->flags              = sf::HookFlag_XInputIsolation | sf::HookFlag_RawInputFilter |
                                  sf::HookFlag_BlockKbmInput |
                                  sf::HookFlag_BlockWinRtGamepad | sf::HookFlag_DirectInputFilter |
                                  sf::HookFlag_FakeFocus | sf::HookFlag_WindowClamp |
                                  sf::HookFlag_VirtualDisplay | sf::HookFlag_PhotonRedirect |
                                  sf::HookFlag_PathRedirect | sf::HookFlag_CrashHandler |
                                  sf::HookFlag_SteamColdClient |
                                  sf::HookFlag_MutexIsolate | sf::HookFlag_GameRegIsolate |
                                  sf::HookFlag_DxgiNoFullscreen | sf::HookFlag_LanSocketBridge;
        cfg->hostPid            = GetCurrentProcessId();
        cfg->targetPid          = pi.dwProcessId;
        cfg->playerIndex        = 1;
        cfg->playerCount        = 2;
        cfg->assignedXInputSlot = 1;
        cfg->coverTaskbar       = 1;
        cfg->topmostEnabled     = 1;
        cfg->steamAppId         = 1326470;
        cfg->targetRect         = {100, 80, 640, 480};

        const fs::path fakeClient64 = tempRoot / L"Player2" / L"game" / L"steamclient64.dll";
        sf::safe_wcscpy(cfg->steamClientDll64, sf::kMaxPathBuf, fakeClient64.wstring());
        sf::safe_wcscpy(cfg->steamPathDir,     sf::kMaxPathBuf, (tempRoot / L"Player2" / L"game").wstring());
        sf::safe_wcscpy(cfg->steamExePath,     sf::kMaxPathBuf, dummyExe.wstring());

        if (!allowedHid.empty()) {
            sf::safe_wcscpy(cfg->allowedHidPath, sf::kMaxHidPathBuf, allowedHid);
        }
        if (!blockedHid.empty()) {
            sf::safe_wcscpy(cfg->blockedHidPaths[0], sf::kMaxHidPathBuf, blockedHid);
            cfg->blockedHidCount = 1;
        }

        sf::safe_wcscpy(cfg->redirectLocalAppDataLow, sf::kMaxPathBuf, isoLocalLow.wstring());
        std::strncpy(cfg->photonTargetIp, "127.0.0.1", sizeof(cfg->photonTargetIp) - 1);
        sf::safe_wcscpy(cfg->logDir, sf::kMaxPathBuf, logDir.wstring());
        sf::safe_wcscpy(cfg->instanceName, 64, L"TestP2");
        sf::safe_wcscpy(cfg->gameProfileId, 64, L"unit_test_game");
    }

    std::string injErr;
    const bool injected = sf::inject_hook_dll_suspended(pi.hProcess, pi.dwProcessId, hookDll, cfg, &injErr);
    SF_CHECK(injected, "2-stage loader-lock-safe DLL injection succeeded: " + injErr);

    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    const DWORD waitRc = WaitForSingleObject(pi.hProcess, 15000);
    DWORD exitCode = 999;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hProcess);
    if (hHostGameMutex) CloseHandle(hHostGameMutex);
    if (hHostProtMutex) CloseHandle(hHostProtMutex);

    SF_CHECK(waitRc == WAIT_OBJECT_0, "Dummy target finished within timeout");
    SF_CHECK(exitCode == 0, "Dummy target exited cleanly with code 0 (zero 0xC0000005 teardown crash!)");

    if (cfg) {
        SF_CHECK(cfg->hookInitDone == 1, "SharedMemory hookInitDone == 1");
        SF_CHECK(cfg->xinputCallsCount >= 2, "Hook intercepted XInputGetState calls inside target");
        SF_CHECK(cfg->winrtBlockedCount >= 1, "Hook blocked WinRT Windows.Gaming.Input.Gamepad");
        SF_CHECK(cfg->wndProcFocusBlocks >= 3, "WndProc subclass blocked all 3 synchronous SendMessageW focus-loss calls");
        SF_CHECK(cfg->pathRedirectCount >= 1, "Hook intercepted SHGetKnownFolderPath inside target");
        SF_CHECK(cfg->focusSpoofCount >= 1, "Hook intercepted GetForegroundWindow/GetActiveWindow inside target");
        SF_CHECK(cfg->steamRegRedirects >= 4, "Hook intercepted Virtual Steam ActiveProcess registry queries");
        SF_CHECK(cfg->displaySpoofCount >= 4, "Hook intercepted Virtual Display queries (GetSystemMetrics/GetMonitorInfo/EnumDisplaySettings)");
        SF_CHECK(cfg->photonDnsRedirects >= 2, "Hook intercepted Photon DNS queries (ns.photonengine.io & ns.exitgames.com)");
        SF_CHECK(cfg->mutexIsolations >= 2, "Hook intercepted & isolated game single-instance Mutex calls");
        SF_CHECK(cfg->gameRegRedirects >= 1, "Hook intercepted & redirected HKCU game registry writes");
        SF_CHECK((static_cast<uint32_t>(cfg->activeHooksMask) & sf::HookFlag_DxgiNoFullscreen) != 0,
                 "DXGI anti-exclusive-fullscreen hook attached dynamically via LoadLibraryExW");
        SF_CHECK(cfg->lanReuseAddrFixes >= 2, "Native LAN Socket Bridge auto-applied SO_REUSEADDR on UDP bind()");
        SF_CHECK(cfg->lanBroadcastRelays >= 1, "Native LAN Socket Bridge mirrored subnet broadcast to loopback/VPN peers");
        UnmapViewOfFile(cfg);
    }
    if (hShm) CloseHandle(hShm);

    std::map<std::string, std::string> kv;
    std::ifstream resIn(resultFile);
    std::string line;
    while (std::getline(resIn, line)) {
        const auto eq = line.find('=');
        if (eq != std::string::npos) {
            kv[line.substr(0, eq)] = line.substr(eq + 1);
        }
    }

    SF_CHECK(sf::to_lower_ascii(kv["LOCAL_LOW"]) == sf::to_lower_ascii(sf::wide_to_utf8(isoLocalLow.wstring())),
             "SHGetKnownFolderPath(LocalAppDataLow) redirected to isolated per-player folder");
    SF_CHECK(kv["XINPUT_RC1"] == std::to_string(ERROR_DEVICE_NOT_CONNECTED),
             "XInputGetState(1) forced to ERROR_DEVICE_NOT_CONNECTED (1167)");
    SF_CHECK(kv["WINRT_HR"] == std::to_string(static_cast<unsigned long>(CLASS_E_CLASSNOTAVAILABLE)),
             "RoGetActivationFactory(Windows.Gaming.Input.Gamepad) returned CLASS_E_CLASSNOTAVAILABLE");
    SF_CHECK(kv["ORIG_WNDPROC_FOCUS_LOSS"] == "0",
             "Original game WndProc received ZERO WM_ACTIVATEAPP/WM_ACTIVATE/WM_KILLFOCUS focus losses!");
    SF_CHECK(kv["FAKE_FOCUS_MATCH"] == "1", "Fake Focus spoofed GetForegroundWindow & GetActiveWindow");
    SF_CHECK(kv["CLAMPED_W"] == "640" && kv["CLAMPED_H"] == "480",
             "WindowClamp kept SetWindowPos locked to targetRect 640x480");
    SF_CHECK(kv["IS_TOPMOST"] == "1", "WS_EX_TOPMOST applied cleanly to cover Windows 11 taskbar");
    const std::string expectClient64 = sf::wide_to_utf8((tempRoot / L"Player2" / L"game" / L"steamclient64.dll").wstring());
    SF_CHECK(sf::to_lower_ascii(kv["VIRT_STEAM_CLIENT64"]) == sf::to_lower_ascii(expectClient64),
             "Virtual Steam Registry returned per-instance steamclient64.dll without modifying real Windows Registry");
    SF_CHECK(kv["VIRT_STEAM_PID_MATCH"] == "1", "Virtual Steam ActiveProcess\\pid matched target process PID");
    SF_CHECK(kv["VIRT_ACTIVE_USER"] == std::to_string(0x03100004u + 1u), "Virtual Steam ActiveUser unique per player");
    SF_CHECK(kv["VIRT_UNIVERSE"] == "Public", "Virtual Steam Universe returned Public");
    SF_CHECK(kv["SM_CX"] == "640" && kv["SM_CY"] == "480", "Virtual Display spoofed GetSystemMetrics(SM_CXSCREEN/SM_CYSCREEN) to 640x480");
    SF_CHECK(kv["SPI_WA"] == "100,80,640x480", "Virtual Display spoofed SPI_GETWORKAREA to 100,80,640x480");
    SF_CHECK(kv["DM_CUR"] == "640x480", "Virtual Display spoofed EnumDisplaySettings(ENUM_CURRENT_SETTINGS) to 640x480");
    SF_CHECK(kv["DM_MODE0"] == "640x480", "Virtual Display injected 640x480 as mode #0 in EnumDisplaySettings");
    SF_CHECK(kv["MON_INFO"] == "100,80,640x480", "Virtual Display spoofed GetMonitorInfoW rcMonitor to 100,80,640x480");
    SF_CHECK(!kv["DM_ENUM_COUNT"].empty() && std::stoi(kv["DM_ENUM_COUNT"]) > 1 && std::stoi(kv["DM_ENUM_COUNT"]) < 2000,
             "EnumDisplaySettingsW enumeration loop terminated cleanly with >1 modes");
    SF_CHECK(kv["PHOTON_DNS_A"] == "127.0.0.1", "In-process getaddrinfo(ns.photonengine.io) redirected to 127.0.0.1");
    SF_CHECK(kv["PHOTON_DNS_W"] == "127.0.0.1", "In-process GetAddrInfoW(ns.exitgames.com) redirected to 127.0.0.1");
    SF_CHECK(kv["KBM_BLOCKED_OK"] == "1", "BlockKbmInput blocks clicks & typing on gamepad slots when Ctrl+Home is OFF");
    SF_CHECK(kv["KBM_UNLOCKED_OK"] == "1", "Live Ctrl+Home toggle (kbmUnlocked=1) immediately unlocks mouse/keyboard input");
    SF_CHECK(kv["MUTEX_ISO_NEW_OK"] == "1", "Single-instance CreateMutexW isolated cleanly (did NOT collide with host mutex!)");
    SF_CHECK(kv["MUTEX_ISO_SAME_A_OK"] == "1", "CreateMutexA mapped deterministically to same per-player isolated mutex");
    SF_CHECK(kv["MUTEX_ALLOWLIST_OK"] == "1", "Protected Local\\SplitForge_* mutex left untouched by allowlist");
    SF_CHECK(kv["GAME_REG_WRITE_OK"] == "1", "Per-player HKCU game registry write succeeded");
    SF_CHECK(kv["WINMM_JOY_COUNT"] == "1", "WinMM legacy joyGetNumDevs isolated to 1 gamepad slot");
    SF_CHECK(kv["DXGI_FACTORY_OK"] == "1", "CreateDXGIFactory1 succeeded cleanly with DXGI anti-fullscreen hook active");
    SF_CHECK(kv["LAN_DUAL_BIND_OK"] == "1", "Two UDP sockets bound the exact same discovery port with ZERO WSAEADDRINUSE");
    SF_CHECK(kv["LAN_BCAST_MIRROR_OK"] == "1", "Subnet broadcast datagram transparently received locally via SplitForge LAN Bridge");
    SF_CHECK(kv["STEAM_PORT_EXCL_OK"] == "1", "Steam-emu port 47584 preserved WSAEADDRINUSE exclusivity (prevents SOTF P2P collision)");
    SF_CHECK(kv["MINIMIZE_OK"] == "1", "Live Ctrl+Down minimized=1 allowed window to minimize cleanly without WindowClamp fighting");
    SF_CHECK(kv["RESTORE_CLAMP_OK"] == "1", "Live Ctrl+Down minimized=0 cleanly restored and re-clamped window to 640x480");
    SF_CHECK(kv["NV_PBUF_REJECT_OK"] == "1", "Hidden NVIDIA NVOpenGLPbuffer window NEVER stole mainHwnd from real game window");
    SF_CHECK(kv["MAX_BLOCK_OK"] == "1", "ShowWindow(SW_MAXIMIZE) blocked and kept window locked to split-screen 640x480");

    // Verifica zero poluição no HKCU do host e o valor isolado exato em VirtualReg\unit_test_game\P2
    {
        HKEY hReal = nullptr;
        const LSTATUS rcReal = RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\SplitForgeDummyVendor\\DummyGame", 0, KEY_READ, &hReal);
        if (hReal) RegCloseKey(hReal);
        SF_CHECK(rcReal != ERROR_SUCCESS, "Real host HKCU\\Software\\SplitForgeDummyVendor was NEVER polluted!");

        HKEY hVirt = nullptr;
        DWORD val = 0, bytes = sizeof(val), type = 0;
        const LSTATUS rcVirt = RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\SplitForge\\VirtualReg\\unit_test_game\\P2\\Software\\SplitForgeDummyVendor\\DummyGame",
            0, KEY_READ, &hVirt);
        if (rcVirt == ERROR_SUCCESS && hVirt) {
            RegQueryValueExW(hVirt, L"TestWidth", nullptr, &type, reinterpret_cast<LPBYTE>(&val), &bytes);
            RegCloseKey(hVirt);
        }
        SF_CHECK(rcVirt == ERROR_SUCCESS && val == 1280,
                 "Isolated per-player HKCU VirtualReg key stored TestWidth=1280 cleanly");

        // Remove a chave temporária de registro do teste
        RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\SplitForge\\VirtualReg\\unit_test_game");
    }

    // Verifica a detecção automática do steamclient64.dll do ColdClient do gbe_fork no host
    const fs::path autoCc = sf::GameLibrary::autodetect_coldclient_dir();
    if (!autoCc.empty()) {
        const auto ccVal = sf::SteamEmuManager::validate_coldclient_files(autoCc, {});
        SF_CHECK(ccVal.ok && !ccVal.exportMismatchWarn,
                 "Auto-detected modern gbe_fork ColdClient steamclient64.dll cleanly: " + ccVal.message);
    }

    if (hostGamepads.size() >= 2) {
        SF_CHECK(kv["VISIBLE_HID_GAMEPADS"] == "1",
                 "RawInput HID isolation hid the other physical gamepad (saw only 1 of " +
                     std::to_string(hostGamepads.size()) + ")");
        SF_CHECK(kv["BLOCKED_OPEN_DENIED"] == "1",
                 "CreateFileW on the other player's HID gamepad returned ERROR_ACCESS_DENIED");
        if (sf::to_lower_ascii(sf::wide_to_utf8(allowedHid)).find("&ig_") != std::string::npos) {
            SF_CHECK(sf::to_lower_ascii(kv["FIRST_HID_NAME"]).find("&ig_00") != std::string::npos,
                     "RIDI_DEVICENAME rewrote Player 2 gamepad &IG_0X -> &IG_00 for Unity/XInput pairing");
        }
    }

    // Verifica a detecção de exports do PE contra a steam_api64.dll real do Sons Of The Forest, se existir
    const fs::path sotfApi = L"D:\\SteamLibrary\\steamapps\\common\\Sons Of The Forest\\SonsOfTheForest_Data\\Plugins\\x86_64\\steam_api64.dll";
    std::error_code ec;
    if (fs::exists(sotfApi, ec)) {
        SF_CHECK(sf::SteamEmuManager::pe_exports_symbol(sotfApi, "SteamInternal_SteamAPI_Init"),
                 "Detected SteamInternal_SteamAPI_Init export on real SOTF steam_api64.dll");
    }
}

void test_lan_network_and_remote_friends(const fs::path& tempRoot) {
    std::cout << "-- Test 7: LanNetwork, Remote Friends Invite & disable_lan_only=1 --\n";

    // Validação de IPv4
    SF_CHECK(sf::LanNetwork::is_valid_ipv4("127.0.0.1"), "Accepts loopback IPv4");
    SF_CHECK(sf::LanNetwork::is_valid_ipv4("26.15.80.12"), "Accepts Radmin VPN IPv4");
    SF_CHECK(sf::LanNetwork::is_valid_ipv4("100.82.10.5"), "Accepts Tailscale CGNAT IPv4");
    SF_CHECK(!sf::LanNetwork::is_valid_ipv4("999.1.1.1"), "Rejects out-of-range octet");
    SF_CHECK(!sf::LanNetwork::is_valid_ipv4("192.168.0"), "Rejects incomplete IPv4");
    SF_CHECK(!sf::LanNetwork::is_valid_ipv4("not.an.ip.addr"), "Rejects non-numeric IPv4");

    // Cálculo do broadcast direcionado da sub-rede
    SF_CHECK(sf::LanNetwork::compute_ipv4_broadcast("192.168.0.4", 24) == "192.168.0.255",
             "Broadcast for 192.168.0.4/24 is 192.168.0.255");
    SF_CHECK(sf::LanNetwork::compute_ipv4_broadcast("26.15.80.12", 8) == "26.255.255.255",
             "Broadcast for Radmin 26.15.80.12/8 is 26.255.255.255");
    SF_CHECK(sf::LanNetwork::compute_ipv4_broadcast("100.64.12.9", 10) == "100.127.255.255",
             "Broadcast for Tailscale 100.64.12.9/10 is 100.127.255.255");

    // Codificação/decodificação do código de convite de 1 clique
    sf::InviteCode inv;
    inv.hostIp        = "26.45.12.88";
    inv.port          = 47584;
    inv.accountOffset = 4;
    const std::string code = sf::LanNetwork::encode_invite_code(inv);
    SF_CHECK(code == "SF1|26.45.12.88|47584|4", "Encoded SF1 invite code format matches");

    sf::InviteCode decoded;
    SF_CHECK(sf::LanNetwork::decode_invite_code("  " + code + " \r\n", decoded), "Decoded trimmed SF1 invite code");
    SF_CHECK(decoded.hostIp == "26.45.12.88" && decoded.port == 47584 && decoded.accountOffset == 4,
             "Decoded SF1 fields match original");
    SF_CHECK(!sf::LanNetwork::decode_invite_code("SF2|1.2.3.4|47584|4", decoded), "Rejects unknown invite version");
    SF_CHECK(!sf::LanNetwork::decode_invite_code("SF1|999.0.0.1|47584|4", decoded), "Rejects invalid IP in invite");

    // Remoção de duplicatas no montador de broadcast para vários destinos
    sf::NetworkAdapterInfo lanAd;
    lanAd.friendlyName  = "Ethernet";
    lanAd.ipv4          = "192.168.0.4";
    lanAd.broadcastIpv4 = "192.168.0.255";
    lanAd.kind          = "LAN";
    sf::NetworkAdapterInfo vpnAd;
    vpnAd.friendlyName  = "Radmin VPN";
    vpnAd.ipv4          = "26.45.12.88";
    vpnAd.broadcastIpv4 = "26.255.255.255";
    vpnAd.kind          = "Radmin VPN";
    vpnAd.isVirtualLan  = true;

    const auto targets = sf::LanNetwork::build_broadcast_targets(
        {"127.0.0.1"}, {"26.99.10.2", "26.99.10.2", "invalid_ip"}, true, {lanAd, vpnAd});
    SF_CHECK(targets.size() == 4, "Broadcast list has 127.0.0.1 + 2 subnet broadcasts + 1 deduped remote peer");
    SF_CHECK(std::find(targets.begin(), targets.end(), "26.99.10.2") != targets.end(),
             "Broadcast list includes remote friend peer IP");
    SF_CHECK(std::find(targets.begin(), targets.end(), "26.255.255.255") != targets.end(),
             "Broadcast list includes VPN directed broadcast");

    // A enumeração somente leitura dos adaptadores IPv4 do host não trava e retorna IPs válidos
    const auto hostAdapters = sf::LanNetwork::enumerate_ipv4_adapters();
    for (const auto& a : hostAdapters) {
        SF_CHECK(sf::LanNetwork::is_valid_ipv4(a.ipv4), "Host adapter IPv4 is valid: " + a.ipv4);
    }

    // Verifica a exclusão do OnlineFix no WorkspaceBuilder quando excludeOnlineFix=true
    const fs::path ofGameDir = tempRoot / L"MockPeak";
    fs::create_directories(ofGameDir);
    const fs::path ofExe = ofGameDir / L"MockPeak.exe";
    const fs::path ofDll = ofGameDir / L"OnlineFix64.dll";
    const fs::path ofWinmm = ofGameDir / L"winmm.dll";
    { std::ofstream(ofExe) << "MOCK_PEAK_EXE"; }
    { std::ofstream(ofDll) << "ONLINEFIX_ORIG"; }
    { std::ofstream(ofWinmm) << "WINMM_PROXY"; }

    sf::GameProfile ofProf;
    ofProf.id = "mock_peak";
    ofProf.workspace.excludeOnlineFix = true;
    sf::InstanceWorkspace ofWs;
    std::string err;
    SF_CHECK(sf::WorkspaceBuilder::build_instance_workspace(ofGameDir, ofExe, ofProf, tempRoot / L"OfInst", 0, ofWs, &err),
             "Build workspace with excludeOnlineFix=true");
    SF_CHECK(!fs::exists(ofWs.gameLinkDir / L"OnlineFix64.dll"), "OnlineFix64.dll excluded from isolated instance");
    SF_CHECK(!fs::exists(ofWs.gameLinkDir / L"winmm.dll"), "winmm.dll proxy excluded from isolated instance");
    SF_CHECK(fs::exists(ofDll) && fs::exists(ofWinmm), "Original OnlineFix files untouched in source folder");

    // Verifica que o SteamEmuManager grava disable_lan_only=1 e o IP do amigo remoto em custom_broadcasts.txt
    const fs::path autoCc = sf::GameLibrary::autodetect_coldclient_dir();
    if (!autoCc.empty()) {
        sf::AppSettings st;
        st.coldClientDir             = autoCc;
        st.autoBroadcastLocalSubnets = false;
        st.remotePeerIps             = {"26.99.10.2", "100.82.10.5"};
        st.steamAccountOffset        = 4;

        sf::GameProfile emuProf;
        emuProf.id = "test_emu";
        emuProf.steamAppId = 3527290;
        emuProf.steamEmu.enabled               = true;
        emuProf.steamEmu.mode                  = "coldclient";
        emuProf.steamEmu.allowExternalInternet = true;
        emuProf.steamEmu.listenPortBase        = 47584;

        const uint64_t remoteSteamId = emuProf.steamEmu.baseSteamId + st.steamAccountOffset + 0;
        const auto dep = sf::SteamEmuManager::deploy_for_instance(
            st, emuProf, ofWs, 3527290, 0, "RemoteFriend", remoteSteamId);
        SF_CHECK(dep.ok && dep.usedColdClient, "ColdClient deploy succeeded in unit test");

        std::ifstream mainIniIn(ofWs.gameLinkDir / L"steam_settings" / L"configs.main.ini");
        std::ostringstream mainSs;
        mainSs << mainIniIn.rdbuf();
        const std::string mainTxt = mainSs.str();
        SF_CHECK(mainTxt.find("disable_lan_only=1") != std::string::npos,
                 "configs.main.ini sets disable_lan_only=1 so Photon/EOS/VPN sockets are not blocked");
        SF_CHECK(mainTxt.find("listen_port=47584") != std::string::npos,
                 "configs.main.ini sets shared listen_port=47584");

        std::ifstream bcastIn(ofWs.gameLinkDir / L"steam_settings" / L"custom_broadcasts.txt");
        std::ostringstream bcastSs;
        bcastSs << bcastIn.rdbuf();
        const std::string bcastTxt = bcastSs.str();
        SF_CHECK(bcastTxt.find("127.0.0.1") != std::string::npos &&
                 bcastTxt.find("26.99.10.2") != std::string::npos &&
                 bcastTxt.find("100.82.10.5") != std::string::npos,
                 "custom_broadcasts.txt includes loopback + all remote friend VPN IPs");

        std::ifstream userIn(ofWs.gameLinkDir / L"steam_settings" / L"configs.user.ini");
        std::ostringstream userSs;
        userSs << userIn.rdbuf();
        SF_CHECK(userSs.str().find("account_steamid=" + std::to_string(remoteSteamId)) != std::string::npos,
                 "configs.user.ini records offset-shifted SteamID for remote friend PC");
    }

    // Verifica que os perfis embutidos do PEAK e do Sons Of The Forest carregam com allowExternalInternet=true
    const fs::path exeDir = get_exe_dir();
    sf::GameProfile peakProf;
    if (fs::exists(exeDir / L"profiles" / L"peak.json")) {
        SF_CHECK(sf::ProfileManager::load_profile_file(exeDir / L"profiles" / L"peak.json", peakProf, &err),
                 "Bundled profiles/peak.json parses cleanly");
        SF_CHECK(peakProf.steamAppId == 3527290 && peakProf.steamEmu.allowExternalInternet,
                 "PEAK profile has AppID 3527290 and allowExternalInternet=true");
    }
    sf::GameProfile sotfProf;
    if (fs::exists(exeDir / L"profiles" / L"sons_of_the_forest.json")) {
        SF_CHECK(sf::ProfileManager::load_profile_file(exeDir / L"profiles" / L"sons_of_the_forest.json", sotfProf, &err),
                 "Bundled profiles/sons_of_the_forest.json parses cleanly");
        SF_CHECK(sotfProf.steamEmu.allowExternalInternet,
                 "Sons Of The Forest profile has allowExternalInternet=true for remote VPN friends");
    }
    if (fs::exists(exeDir / L"profiles" / L"peak.json")) {
        SF_CHECK(peakProf.steamEmu.enableLocalPhotonServer,
                 "Bundled profiles/peak.json enables embedded local Photon server");
        SF_CHECK(peakProf.launchDelayMs == 0,
                 "Bundled profiles/peak.json defaults to simultaneous launch (launch_delay_ms=0)");
        SF_CHECK(peakProf.hooks.enableMutexIsolate && peakProf.hooks.enableGameRegIsolate && peakProf.hooks.enableDxgiNoFullscreen,
                 "Bundled profiles/peak.json enables P0 universal hooks (Mutex + HKCU Reg + DXGI)");
    }
    if (fs::exists(exeDir / L"profiles" / L"sons_of_the_forest.json")) {
        SF_CHECK(sotfProf.launchDelayMs == 0,
                 "Bundled profiles/sons_of_the_forest.json defaults to simultaneous launch (launch_delay_ms=0)");
    }
}

void test_fast_library_cache_and_parallel_journal(const fs::path& tempRoot) {
    std::cout << "-- Test 9: Fast Library Cache, Pruned Scan, Settings & Thread-Safe BackupJournal --\n";

    // 1. Persistência das configurações simultaneousLaunch e uiScalePercent
    const fs::path setPath = tempRoot / L"test_settings.json";
    sf::GameLibrary lib;
    sf::AppSettings stIn;
    stIn.simultaneousLaunch = true;
    stIn.uiScalePercent     = 125;
    SF_CHECK(lib.save_settings(setPath, stIn), "Saved settings.json with simultaneousLaunch & uiScalePercent");

    sf::AppSettings stOut;
    SF_CHECK(lib.load_settings(setPath, stOut), "Loaded settings.json");
    SF_CHECK(stOut.simultaneousLaunch == true && stOut.uiScalePercent == 125,
             "Round-tripped simultaneousLaunch=true and uiScalePercent=125");

    // 2. Sondagem rápida O(1) do Unity + varredura podada + ida e volta do library_cache.json persistente
    const fs::path customRoot = tempRoot / L"MockCustomGames";
    const fs::path mockGame   = customRoot / L"FastUnityCoop";
    fs::create_directories(mockGame / L"FastUnityCoop_Data" / L"Plugins" / L"x86_64");
    fs::create_directories(mockGame / L"FastUnityCoop_Data" / L"Managed");
    fs::create_directories(mockGame / L"Assets" / L"Textures" / L"HeavyDir");
    write_minimal_pe_exe(mockGame / L"FastUnityCoop.exe", true, 4096);
    { std::ofstream(mockGame / L"UnityPlayer.dll") << "UNITY"; }
    { std::ofstream(mockGame / L"FastUnityCoop_Data" / L"Plugins" / L"x86_64" / L"steam_api64.dll") << "API"; }
    { std::ofstream(mockGame / L"FastUnityCoop_Data" / L"Managed" / L"Photon3Unity3D.dll") << "PHOTON"; }

    // 2b. Verifica a detecção automática do global-metadata.dat do IL2CPP (sem pasta Managed/*.dll!)
    const fs::path mockIl2 = customRoot / L"MockIl2CppCoop";
    fs::create_directories(mockIl2 / L"MockIl2CppCoop_Data" / L"il2cpp_data" / L"Metadata");
    write_minimal_pe_exe(mockIl2 / L"MockIl2CppCoop.exe", true, 4096);
    { std::ofstream(mockIl2 / L"UnityPlayer.dll") << "UNITY"; }
    { std::ofstream(mockIl2 / L"GameAssembly.dll") << "IL2CPP"; }
    { std::ofstream(mockIl2 / L"MockIl2CppCoop_Data" / L"il2cpp_data" / L"Metadata" / L"global-metadata.dat", std::ios::binary)
          << "HEADER_BYTES...PhotonRealtime.LoadBalancingClient...Mirror.NetworkManager...END"; }

    sf::AppSettings scanSet;
    scanSet.autoScanExternalGames = false;
    scanSet.customScanFolders.push_back(customRoot);
    const fs::path cacheFile = tempRoot / L"test_library_cache.json";

    const auto pass1 = lib.scan_all_games(scanSet, cacheFile, true);
    SF_CHECK(fs::exists(cacheFile), "Created persistent library_cache.json after scan");
    bool foundFast1 = false;
    bool foundIl2Cpp = false;
    for (const auto& g : pass1) {
        if (g.name == "FastUnityCoop") {
            foundFast1 = (g.engineHint == "unity" && g.hasPhotonSdk && !g.steamApiRelPath.empty());
        } else if (g.name == "MockIl2CppCoop") {
            const auto autoProf = sf::ProfileManager::make_default_profile_for_game(g);
            foundIl2Cpp = (g.engineHint == "unity" && g.hasPhotonSdk && g.hasDirectLanSdk &&
                           autoProf.steamEmu.enableLocalPhotonServer && autoProf.hooks.enableLanSocketBridge);
        }
    }
    SF_CHECK(foundFast1, "Fast O(1) Unity probe detected engine=unity, steam_api64.dll, and Photon3Unity3D.dll");
    SF_CHECK(foundIl2Cpp, "IL2CPP global-metadata.dat auto-detector recognized PhotonRealtime + Mirror without Managed DLLs!");

    const uint64_t tCache0 = GetTickCount64();
    const auto pass2 = lib.scan_all_games(scanSet, cacheFile, false);
    const uint64_t tCacheMs = GetTickCount64() - tCache0;
    bool foundFast2 = false;
    for (const auto& g : pass2) {
        if (g.name == "FastUnityCoop" && g.hasPhotonSdk && g.engineHint == "unity") foundFast2 = true;
    }
    SF_CHECK(foundFast2 && pass2.size() == pass1.size(),
             "Cached library_cache.json reload matched full scan in " + std::to_string(tCacheMs) + " ms");

    // 3. BackupJournal thread-safe com 4 threads de trabalho simultâneas (simulando a preparação paralela das instâncias!)
    const fs::path parDir = tempRoot / L"ParallelJournalFiles";
    fs::create_directories(parDir);
    std::vector<fs::path> parFiles;
    for (int i = 0; i < 4; ++i) {
        fs::path fp = parDir / (L"cfg_" + std::to_wstring(i) + L".txt");
        { std::ofstream(fp) << "ORIG_" << i; }
        parFiles.push_back(fp);
    }

    sf::BackupJournal parJournal(tempRoot / L"par_backups");
    parJournal.init_session("par_test");
    std::vector<std::thread> workers;
    std::atomic<int> okCount{0};
    for (int i = 0; i < 4; ++i) {
        workers.emplace_back([&, i]() {
            if (parJournal.record_file(parFiles[i])) {
                std::ofstream(parFiles[i], std::ios::trunc) << "MODIFIED_" << i;
                okCount.fetch_add(1);
            }
        });
    }
    for (auto& t : workers) t.join();
    SF_CHECK(okCount.load() == 4, "4 parallel threads recorded files in BackupJournal without race conditions");
    SF_CHECK(parJournal.restore_all(), "Parallel BackupJournal restored all 4 files cleanly");
    bool allRestored = true;
    for (int i = 0; i < 4; ++i) {
        std::ifstream ifs(parFiles[i]);
        std::string s;
        std::getline(ifs, s);
        if (s != "ORIG_" + std::to_string(i)) allRestored = false;
    }
    SF_CHECK(allRestored, "All 4 concurrently mutated files restored byte-for-byte");
}

void test_photon_crypto_protocol_and_live_server() {
    std::cout << "-- Test 8: Embedded Photon Crypto (Oakley768/AES-256), Protocol18/16 & Live UDP Server --\n";

    // 1. Diffie-Hellman OakleyPrime768 entre duas partes + ida e volta de AES-256-CBC/PKCS7
    const auto& prime = sf::photon::oakley_prime_768_be();
    const std::vector<uint8_t> gen{sf::photon::kOakleyGenerator};
    const std::vector<uint8_t> clientSec = {0x5A,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xAA,0xBB,0xCC,0xDD,0xEE,0xFF,0x12,0x34,0x56,0x78};
    const std::vector<uint8_t> serverSec = {0x6B,0x99,0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11,0x01,0x23,0x45,0x67,0x89,0xAB,0xCD,0xEF,0x98,0x76};
    const auto clientPub = sf::photon::bigint_mod_pow_be(gen, clientSec, prime);

    sf::photon::PhotonCryptoSession srvCrypto;
    std::vector<uint8_t> serverPub;
    SF_CHECK(srvCrypto.init_deterministic_for_test(serverSec, clientPub, serverPub), "Server Oakley768 DH key derivation succeeded");

    const auto clientShared = sf::photon::bigint_mod_pow_be(serverPub, clientSec, prime);
    std::array<uint8_t, 32> clientAesKey{};
    SF_CHECK(sf::photon::sha256_bytes(clientShared.data(), clientShared.size(), clientAesKey), "Client SHA-256 derived AES-256 key");
    SF_CHECK(clientAesKey == srvCrypto.aes_key(), "Client and Server derived IDENTICAL 256-bit Oakley768 AES keys!");

    const std::string plainStr = "PhotonEncryptedAuthPayload_PEAK_SteamTicket_Test_12345";
    std::vector<uint8_t> cipher, decrypted;
    SF_CHECK(sf::photon::aes256_cbc_encrypt(clientAesKey, reinterpret_cast<const uint8_t*>(plainStr.data()), plainStr.size(), cipher),
             "AES-256-CBC PKCS7 encryption succeeded");
    SF_CHECK(srvCrypto.decrypt(cipher.data(), cipher.size(), decrypted), "Server AES-256-CBC decryption succeeded");
    SF_CHECK(std::string(decrypted.begin(), decrypted.end()) == plainStr, "Decrypted payload matches plaintext byte-for-byte");

    // 2. Ida e volta do Protocol18 e Protocol16 com tipos complexos, incluindo CustomType enxuto (Vector3 do Unity) e BoolArray compactado em bits
    for (auto ver : {sf::photon::ProtocolVersion::V18, sf::photon::ProtocolVersion::V16}) {
        sf::photon::OperationRequest req;
        req.opCode = 253;
        req.params[1] = sf::photon::PhotonValue::make_string("PEAK_Room_Alpha");
        req.params[2] = sf::photon::PhotonValue::make_i32(-123456);
        req.params[3] = sf::photon::PhotonValue::make_i32(42);
        req.params[4] = sf::photon::PhotonValue::make_bool(true);
        req.params[5] = sf::photon::PhotonValue::make_float(3.5f);
        req.params[6] = sf::photon::PhotonValue::make_custom('V', {1,2,3,4,5,6,7,8,9,10,11,12});  // Vector3 do Unity (<100, enxuto no P18!)
        req.params[7] = sf::photon::PhotonValue::make_custom(200, {0xAA, 0xBB, 0xCC});             // CustomType não enxuto (>=100)
        sf::photon::PhotonValue bArr;
        bArr.kind = sf::photon::ValueKind::BoolArray;
        bArr.boolArr = {true, false, true, true, false, false, true, false, true, true, false};
        req.params[8] = bArr;
        auto ht = sf::photon::PhotonValue::make_hashtable();
        sf::photon::hashtable_set(ht, sf::photon::PhotonValue::make_byte(255), sf::photon::PhotonValue::make_string("Player1"));
        req.params[9] = ht;

        const auto encoded = sf::photon::serialize_operation_request(ver, req);
        sf::photon::OperationRequest decoded;
        SF_CHECK(sf::photon::deserialize_operation_request(ver, encoded.data(), encoded.size(), decoded),
                 std::string("Deserialize OperationRequest for Protocol ") + std::to_string(static_cast<int>(ver)));
        SF_CHECK(decoded.opCode == 253 &&
                 decoded.params[1].as_string() == "PEAK_Room_Alpha" &&
                 decoded.params[2].as_int() == -123456 &&
                 decoded.params[3].as_int() == 42 &&
                 decoded.params[4].as_bool() == true &&
                 decoded.params[6].kind == sf::photon::ValueKind::CustomType &&
                 decoded.params[6].customCode == 'V' && decoded.params[6].bytes.size() == 12 &&
                 decoded.params[7].customCode == 200 && decoded.params[7].bytes.size() == 3 &&
                 decoded.params[8].boolArr == bArr.boolArr,
                 std::string("All complex types round-tripped losslessly in Protocol ") + std::to_string(static_cast<int>(ver)));
    }

    // Detecção de Init e InitV3
    const uint8_t initV18[16] = {0xF3, 0x00, 1, 8, 0, 4, 1, 0, 0, 'a','p','p','1',0,0,0};
    sf::photon::InitInfo ii{};
    SF_CHECK(sf::photon::parse_init_message(initV18, sizeof(initV18), ii) && ii.version == sf::photon::ProtocolVersion::V18 && ii.appId == "app1",
             "Parsed Standard Init V18 + AppId");
    const uint8_t initV3[14] = {0xF5, 0x00, 0x00, 18, 4, 1, 6, 0, 0, 4, 'p','e','a','k'};
    SF_CHECK(sf::photon::parse_init_message(initV3, sizeof(initV3), ii) && ii.isV3 && ii.version == sf::photon::ProtocolVersion::V18 && ii.appId == "peak",
             "Parsed InitV3 (0xF5) V18 + AppId");

    // 3. Teste ponta a ponta ao vivo com 2 clientes UDP contra o PhotonLocalServer embutido (portas 15058/15055/15056)
    sf::photon::PhotonLocalServer srv;
    sf::photon::PhotonServerConfig pcfg;
    pcfg.nameServerPort   = 15058;
    pcfg.masterServerPort = 15055;
    pcfg.gameServerPort   = 15056;
    pcfg.enableTcp        = true;
    pcfg.tcpNamePort      = 14533;
    pcfg.tcpMasterPort    = 14530;
    pcfg.tcpGamePort      = 14531;
    std::string srvErr;
    SF_CHECK(srv.start(pcfg, &srvErr), "Started embedded PhotonLocalServer on test UDP ports 15058/15055/15056: " + srvErr);
    if (!srv.is_running()) return;

    auto wr16 = [](uint8_t* p, uint16_t v) { p[0] = static_cast<uint8_t>(v >> 8); p[1] = static_cast<uint8_t>(v & 0xFF); };
    auto wr32 = [](uint8_t* p, uint32_t v) {
        p[0] = static_cast<uint8_t>(v >> 24); p[1] = static_cast<uint8_t>(v >> 16);
        p[2] = static_cast<uint8_t>(v >> 8);  p[3] = static_cast<uint8_t>(v & 0xFF);
    };
    auto rd16 = [](const uint8_t* p) -> uint16_t { return static_cast<uint16_t>((p[0] << 8) | p[1]); };
    auto rd32 = [](const uint8_t* p) -> uint32_t { return (uint32_t(p[0])<<24)|(uint32_t(p[1])<<16)|(uint32_t(p[2])<<8)|p[3]; };

    struct MiniClient {
        SOCKET sock = INVALID_SOCKET;
        sockaddr_in dst{};
        uint16_t peerId = 0xFFFF;
        uint32_t seq    = 0;
        std::array<uint8_t, 32> aesKey{};
        bool encrypted = false;

        bool open(uint16_t port) {
            sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (sock == INVALID_SOCKET) return false;
            DWORD timeoutMs = 1200;
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
            dst.sin_family = AF_INET;
            dst.sin_port   = htons(port);
            inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
            return true;
        }
        void close() { if (sock != INVALID_SOCKET) { closesocket(sock); sock = INVALID_SOCKET; } }

        void send_cmd(uint8_t cmdType, uint8_t chan, const std::vector<uint8_t>& body, uint32_t totalCmdLen = 0) {
            const uint32_t clen = totalCmdLen ? totalCmdLen : static_cast<uint32_t>(12 + body.size());
            std::vector<uint8_t> pkt(12 + clen, 0);
            pkt[0] = static_cast<uint8_t>(peerId >> 8); pkt[1] = static_cast<uint8_t>(peerId & 0xFF);
            pkt[3] = 1;
            pkt[12] = cmdType; pkt[13] = chan; pkt[14] = 1;
            pkt[16] = static_cast<uint8_t>(clen >> 24); pkt[17] = static_cast<uint8_t>(clen >> 16);
            pkt[18] = static_cast<uint8_t>(clen >> 8);  pkt[19] = static_cast<uint8_t>(clen & 0xFF);
            const uint32_t s = ++seq;
            pkt[20] = static_cast<uint8_t>(s >> 24); pkt[21] = static_cast<uint8_t>(s >> 16);
            pkt[22] = static_cast<uint8_t>(s >> 8);  pkt[23] = static_cast<uint8_t>(s & 0xFF);
            if (!body.empty()) std::memcpy(pkt.data() + 24, body.data(), body.size());
            sendto(sock, reinterpret_cast<const char*>(pkt.data()), static_cast<int>(pkt.size()), 0,
                   reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
        }

        // Espera o próximo payload de comando ENet que não seja ACK (ou CT_VERIFYCONNECT)
        bool recv_next(uint8_t& outCmdType, std::vector<uint8_t>& outPayload) {
            uint8_t rx[4096]{};
            for (int tries = 0; tries < 10; ++tries) {
                const int n = recvfrom(sock, reinterpret_cast<char*>(rx), sizeof(rx), 0, nullptr, nullptr);
                if (n < 24) return false;
                const uint8_t ct = rx[12];
                const uint32_t clen = (uint32_t(rx[16])<<24)|(uint32_t(rx[17])<<16)|(uint32_t(rx[18])<<8)|rx[19];
                if (ct == 1) continue;  // pula CT_ACK
                outCmdType = ct;
                if (clen >= 12 && static_cast<int>(12 + clen) <= n) {
                    outPayload.assign(rx + 24, rx + 12 + clen);
                } else {
                    outPayload.clear();
                }
                return true;
            }
            return false;
        }

        bool connect_and_init() {
            std::vector<uint8_t> connectBody(32, 0);
            send_cmd(2, 255, connectBody, 44);
            uint8_t ct = 0; std::vector<uint8_t> p;
            if (!recv_next(ct, p) || ct != 3 || p.size() < 2) return false;
            peerId = static_cast<uint16_t>((p[0] << 8) | p[1]);
            // Envia Init (V18, appId="peak-test")
            std::vector<uint8_t> init(41, 0);
            init[0] = 0xF3; init[1] = 0x00; init[2] = 1; init[3] = 8;
            std::memcpy(init.data() + 9, "peak-test", 9);
            send_cmd(6, 0, init);
            if (!recv_next(ct, p) || ct != 6 || p.size() < 3 || p[0] != 0xF3 || p[1] != 0x01) return false;
            return true;
        }

        bool send_op(uint8_t msgType, const sf::photon::OperationRequest& req, bool enc = false) {
            auto body = sf::photon::serialize_operation_request(sf::photon::ProtocolVersion::V18, req);
            uint8_t mt = msgType;
            if (enc && encrypted) {
                std::vector<uint8_t> c;
                if (!sf::photon::aes256_cbc_encrypt(aesKey, body.data(), body.size(), c)) return false;
                body = std::move(c);
                mt |= 0x80;
            }
            std::vector<uint8_t> msg(2 + body.size());
            msg[0] = 0xF3; msg[1] = mt;
            std::memcpy(msg.data() + 2, body.data(), body.size());
            send_cmd(6, 0, msg);
            return true;
        }

        bool recv_op_response(sf::photon::OperationResponse& resp) {
            uint8_t ct = 0; std::vector<uint8_t> p;
            for (int i = 0; i < 6; ++i) {
                if (!recv_next(ct, p)) return false;
                if (ct != 6 || p.size() < 3 || p[0] != 0xF3) continue;
                const bool isEnc = (p[1] & 0x80) != 0;
                const uint8_t mt = p[1] & 0x7F;
                if (mt != 3 && mt != 7) continue;
                const uint8_t* ptr = p.data() + 2;
                size_t len = p.size() - 2;
                std::vector<uint8_t> dec;
                if (isEnc && encrypted) {
                    if (!sf::photon::aes256_cbc_decrypt(aesKey, ptr, len, dec)) return false;
                    ptr = dec.data(); len = dec.size();
                }
                return sf::photon::deserialize_operation_response(sf::photon::ProtocolVersion::V18, ptr, len, resp);
            }
            return false;
        }

        bool recv_event(sf::photon::EventData& ev) {
            uint8_t ct = 0; std::vector<uint8_t> p;
            for (int i = 0; i < 8; ++i) {
                if (!recv_next(ct, p)) return false;
                if (ct != 6 || p.size() < 3 || p[0] != 0xF3 || (p[1] & 0x7F) != 4) continue;
                return sf::photon::deserialize_event_data(sf::photon::ProtocolVersion::V18, p.data() + 2, p.size() - 2, ev);
            }
            return false;
        }
    };

    // 3a. Verifica o eco instantâneo 0x7D do RegionPinger na porta 15055 do MasterServer
    {
        MiniClient pingC;
        pingC.open(15055);
        uint8_t probe[16] = {0x7D,0x7D,0x7D,0x7D,0x7D,0x7D,0x7D,0x7D,0x7D,0x7D,0x7D,0x7D,1,2,3,4};
        sendto(pingC.sock, reinterpret_cast<const char*>(probe), 16, 0,
               reinterpret_cast<const sockaddr*>(&pingC.dst), sizeof(pingC.dst));
        uint8_t echo[32]{};
        const int rn = recvfrom(pingC.sock, reinterpret_cast<char*>(echo), sizeof(echo), 0, nullptr, nullptr);
        SF_CHECK(rn == 16 && std::memcmp(probe, echo, 16) == 0, "MasterServer echoed Photon RegionPinger 0x7D probe instantaneously");
        pingC.close();
    }

    // 3b. NameServer (15058): Connect -> Init -> DH Oakley768 -> OpAuthenticate criptografado (ticket falso do Steam) -> ReturnCode 0!
    std::string tokenP1;
    {
        MiniClient ns;
        SF_CHECK(ns.open(15058) && ns.connect_and_init(), "Client connected & initialized against embedded NameServer :15058");

        // InternalOperationRequest do Diffie-Hellman, OpCode 0
        sf::photon::OperationRequest dhReq;
        dhReq.opCode = 0;
        dhReq.params[1] = sf::photon::PhotonValue::make_bytes(clientPub);
        ns.send_op(6, dhReq, false);
        sf::photon::OperationResponse dhResp;
        SF_CHECK(ns.recv_op_response(dhResp) && dhResp.returnCode == 0 && dhResp.params.count(1) > 0,
                 "NameServer completed Oakley768 Diffie-Hellman InitEncryption handshake");
        const auto shared = sf::photon::bigint_mod_pow_be(dhResp.params[1].bytes, clientSec, prime);
        sf::photon::sha256_bytes(shared.data(), shared.size(), ns.aesKey);
        ns.encrypted = true;

        // OpAuthenticate (230) criptografado com ticket falso do Steam do Goldberg (a chamada exata que retornava 32755 no Photon Cloud!)
        sf::photon::OperationRequest authReq;
        authReq.opCode = 230;
        authReq.params[224] = sf::photon::PhotonValue::make_string("peak-test");
        authReq.params[220] = sf::photon::PhotonValue::make_string("3.1");
        authReq.params[225] = sf::photon::PhotonValue::make_string("76561197960287930");
        authReq.params[217] = sf::photon::PhotonValue::make_byte(1);  // CustomAuthenticationType.Steam
        authReq.params[216] = sf::photon::PhotonValue::make_string("ticket=GOLDBERG_LOCAL_TICKET");
        ns.send_op(2, authReq, true);

        sf::photon::OperationResponse authResp;
        SF_CHECK(ns.recv_op_response(authResp) && authResp.returnCode == 0,
                 "Encrypted OpAuthenticate(Steam) returned ReturnCode 0 (OK) instead of 32755!");
        SF_CHECK(authResp.params[230].as_string() == "127.0.0.1:15055",
                 "NameServer returned local MasterServer address 127.0.0.1:15055");
        tokenP1 = authResp.params[221].as_string();
        SF_CHECK(!tokenP1.empty(), "NameServer issued session token");
        ns.close();
    }

    // 3c. GameServer (15056): P1 cria a sala + guarda em cache o Instantiate(Vector3) do PUN2 -> P2 entra e recebe EvJoin + o Vector3 reenviado!
    {
        MiniClient p1, p2;
        SF_CHECK(p1.open(15056) && p1.connect_and_init(), "P1 connected to embedded GameServer :15056");
        SF_CHECK(p2.open(15056) && p2.connect_and_init(), "P2 connected to embedded GameServer :15056");

        sf::photon::OperationRequest a1, a2;
        a1.opCode = 230; a1.params[221] = sf::photon::PhotonValue::make_string(tokenP1);
        a2.opCode = 230; a2.params[224] = sf::photon::PhotonValue::make_string("peak-test");
        a2.params[220] = sf::photon::PhotonValue::make_string("3.1");
        a2.params[225] = sf::photon::PhotonValue::make_string("76561197960287931");
        p1.send_op(2, a1); p2.send_op(2, a2);
        sf::photon::OperationResponse r1, r2;
        SF_CHECK(p1.recv_op_response(r1) && r1.returnCode == 0 && p2.recv_op_response(r2) && r2.returnCode == 0,
                 "P1 and P2 authenticated on GameServer :15056");

        // P1 CreateGame("PEAK_ROOM")
        sf::photon::OperationRequest cg;
        cg.opCode = 227; cg.params[255] = sf::photon::PhotonValue::make_string("PEAK_ROOM");
        p1.send_op(2, cg);
        sf::photon::OperationResponse cgResp;
        SF_CHECK(p1.recv_op_response(cgResp) && cgResp.returnCode == 0 && cgResp.params[254].as_int() == 1,
                 "P1 created room PEAK_ROOM and became Actor #1");
        sf::photon::EventData evJoin1;
        SF_CHECK(p1.recv_event(evJoin1) && evJoin1.code == 255, "P1 received EvJoin (255)");

        // P1 dispara o evento Instantiate do PUN2 em cache (código 202, Cache=AddToRoomCache=4) com CustomType Vector3
        sf::photon::OperationRequest re;
        re.opCode = 253;
        re.params[244] = sf::photon::PhotonValue::make_byte(202);
        re.params[247] = sf::photon::PhotonValue::make_byte(4);  // AddToRoomCache
        re.params[246] = sf::photon::PhotonValue::make_byte(0);  // Os outros
        re.params[245] = sf::photon::PhotonValue::make_custom('V', {0x10,0x20,0x30,0x40,0x50,0x60,0x70,0x80,0x90,0xA0,0xB0,0xC0});
        p1.send_op(2, re);

        // P2 entra em "PEAK_ROOM"
        sf::photon::OperationRequest jg;
        jg.opCode = 226; jg.params[255] = sf::photon::PhotonValue::make_string("PEAK_ROOM");
        p2.send_op(2, jg);
        sf::photon::OperationResponse jgResp;
        SF_CHECK(p2.recv_op_response(jgResp) && jgResp.returnCode == 0 && jgResp.params[254].as_int() == 2,
                 "P2 joined room PEAK_ROOM and became Actor #2");

        sf::photon::EventData evJoin2, evCached;
        SF_CHECK(p2.recv_event(evJoin2) && evJoin2.code == 255, "P2 received EvJoin (255)");
        SF_CHECK(p2.recv_event(evCached) && evCached.code == 202 &&
                 evCached.params[245].kind == sf::photon::ValueKind::CustomType &&
                 evCached.params[245].customCode == 'V' && evCached.params[245].bytes.size() == 12 &&
                 evCached.params[245].bytes[0] == 0x10 && evCached.params[245].bytes[11] == 0xC0,
                 "P2 automatically received P1's cached PUN2 Instantiate event with lossless Unity Vector3 bytes!");

        p1.close();
        p2.close();
    }

    // 3d. Teste do transporte TCP do Photon (Ping 0xF0 + enquadramento 0xFB + Init + OpAuthenticate -> 127.0.0.1:14530)
    {
        SOCKET ts = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        DWORD toMs = 1500;
        setsockopt(ts, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&toMs), sizeof(toMs));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port   = htons(14533);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        const bool connOk = (ts != INVALID_SOCKET && connect(ts, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        SF_CHECK(connOk, "Connected TCP Photon client to embedded NameServer :14533");
        if (connOk) {
            // Ping TCP de 5 bytes -> espera Pong de 9 bytes ecoando os bytes de horário do cliente
            const uint8_t ping5[5] = {0xF0, 0x11, 0x22, 0x33, 0x44};
            send(ts, reinterpret_cast<const char*>(ping5), 5, 0);
            uint8_t pong9[9]{};
            const int pn = recv(ts, reinterpret_cast<char*>(pong9), 9, MSG_WAITALL);
            SF_CHECK(pn == 9 && pong9[0] == 0xF0 &&
                     pong9[5] == 0x11 && pong9[6] == 0x22 && pong9[7] == 0x33 && pong9[8] == 0x44,
                     "Photon TCP NameServer answered 5-byte 0xF0 Ping with exact 9-byte Pong");

            auto send_tcp_frame = [&](const std::vector<uint8_t>& payload) {
                const uint32_t total = static_cast<uint32_t>(7 + payload.size());
                std::vector<uint8_t> f(total, 0);
                f[0] = 0xFB; wr32(f.data() + 1, total); f[5] = 0; f[6] = 0;
                std::memcpy(f.data() + 7, payload.data(), payload.size());
                send(ts, reinterpret_cast<const char*>(f.data()), static_cast<int>(f.size()), 0);
            };
            auto recv_tcp_frame = [&](std::vector<uint8_t>& outPayload) -> bool {
                uint8_t hdr[7]{};
                if (recv(ts, reinterpret_cast<char*>(hdr), 7, MSG_WAITALL) != 7 || hdr[0] != 0xFB) return false;
                const uint32_t total = rd32(hdr + 1);
                if (total < 7 || total > 65536) return false;
                outPayload.resize(total - 7);
                if (!outPayload.empty()) {
                    if (recv(ts, reinterpret_cast<char*>(outPayload.data()), static_cast<int>(outPayload.size()), MSG_WAITALL) !=
                        static_cast<int>(outPayload.size())) return false;
                }
                return true;
            };

            // Envia Init (V18)
            std::vector<uint8_t> init(41, 0);
            init[0] = 0xF3; init[1] = 0x00; init[2] = 1; init[3] = 8;
            std::memcpy(init.data() + 9, "tcp-game", 8);
            send_tcp_frame(init);
            std::vector<uint8_t> initResp;
            SF_CHECK(recv_tcp_frame(initResp) && initResp.size() >= 3 && initResp[0] == 0xF3 && initResp[1] == 0x01,
                     "Photon TCP NameServer returned 0xFB-framed InitResponse");

            // Envia OpAuthenticate (230) -> espera ReturnCode 0 + MasterServer TCP 127.0.0.1:14530
            sf::photon::OperationRequest auth;
            auth.opCode = 230;
            auth.params[224] = sf::photon::PhotonValue::make_string("tcp-game");
            auth.params[225] = sf::photon::PhotonValue::make_string("TCP_USER_1");
            const auto body = sf::photon::serialize_operation_request(sf::photon::ProtocolVersion::V18, auth);
            std::vector<uint8_t> msg(2 + body.size());
            msg[0] = 0xF3; msg[1] = 2;
            std::memcpy(msg.data() + 2, body.data(), body.size());
            send_tcp_frame(msg);

            std::vector<uint8_t> respFrame;
            sf::photon::OperationResponse opResp;
            const bool gotAuth = recv_tcp_frame(respFrame) && respFrame.size() >= 3 && respFrame[0] == 0xF3 &&
                                 sf::photon::deserialize_operation_response(
                                     sf::photon::ProtocolVersion::V18, respFrame.data() + 2, respFrame.size() - 2, opResp);
            SF_CHECK(gotAuth && opResp.returnCode == 0 && opResp.params[230].as_string() == "127.0.0.1:14530",
                     "Photon TCP OpAuthenticate returned ReturnCode 0 and TCP MasterServer 127.0.0.1:14530!");
        }
        if (ts != INVALID_SOCKET) closesocket(ts);
    }

    srv.stop();
    SF_CHECK(!srv.is_running(), "Embedded PhotonLocalServer stopped cleanly");
    (void)wr16; (void)wr32; (void)rd16; (void)rd32;
}

void test_self_contained_runtime_and_live_steam_lan_multiplayer(const fs::path& tempRoot) {
    std::cout << "-- Test 10: Self-Contained runtime\\steam Auto-Migration & Live 2-Process Steamworks LAN Lobby Proof --\n";

    wchar_t selfBuf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, selfBuf, MAX_PATH * 2);
    const fs::path binDir   = fs::path(selfBuf).parent_path();
    const fs::path hookDll  = binDir / L"splitforge_hook64.dll";
    const fs::path dummyExe = binDir / L"splitforge_dummy_target.exe";
    const fs::path ownRtDir = binDir / L"runtime" / L"steam";

    // 1. Verifica que o SplitForge encontra o SEU PRÓPRIO runtime\steam portátil sem nenhuma pasta de terceiros
    const fs::path autoDir = sf::GameLibrary::autodetect_coldclient_dir();
    SF_CHECK(autoDir == ownRtDir && fs::exists(ownRtDir / L"steamclient64.dll"),
             "autodetect_coldclient_dir resolved directly to SplitForge's own portable runtime\\steam");

    const auto rtVal = sf::SteamEmuManager::validate_coldclient_files({}, {});
    SF_CHECK(rtVal.ok && !rtVal.exportMismatchWarn && rtVal.resolvedDll64 == (ownRtDir / L"steamclient64.dll"),
             "validate_coldclient_files succeeded with empty user settings using built-in runtime\\steam\\steamclient64.dll");
    SF_CHECK(!rtVal.resolvedDll32.empty() && fs::exists(rtVal.resolvedDll32),
             "32-bit companion steamclient.dll also packaged inside runtime\\steam");

    // 2. Verifica a migração automática do settings.json para longe dos caminhos legados do NucleusApp
    const fs::path migPath = tempRoot / L"legacy_settings_migration.json";
    {
        std::ofstream ofs(migPath);
        ofs << R"({"coldclient_dir":"C:\\NucleusApp\\handlers\\Sons Of The Forest","goldberg_dir":"C:\\NucleusApp\\utils\\GoldbergEmu"})";
    }
    sf::GameLibrary lib;
    sf::AppSettings migrated{};
    SF_CHECK(lib.load_settings(migPath, migrated), "Loaded legacy settings.json for migration test");
    SF_CHECK(migrated.coldClientDir == ownRtDir,
             "Legacy NucleusApp coldclient_dir auto-migrated to SplitForge's own portable runtime\\steam");
    SF_CHECK(sf::to_lower_ascii(sf::wide_to_utf8(migrated.goldbergDir.wstring())).find("nucleusapp") == std::string::npos,
             "Legacy NucleusApp goldberg_dir cleared cleanly during migration");

    // 3. Implanta 2 instâncias isoladas de jogador (Jogador 1 e Jogador 2) usando SÓ o runtime\steam embutido
    sf::AppSettings liveSettings{};
    liveSettings.coldClientDir.clear();   // Prova que não é preciso nenhuma configuração externa!
    liveSettings.goldbergDir.clear();
    liveSettings.autoBroadcastLocalSubnets = true;

    sf::GameProfile liveProf{};
    liveProf.id                             = "steam_lan_proof";
    liveProf.steamAppId                     = 480;
    liveProf.steamEmu.enabled               = true;
    liveProf.steamEmu.mode                  = "coldclient";
    liveProf.steamEmu.listenPortBase        = 47684;  // Porta de teste dedicada para que jogos reais nunca colidam
    liveProf.steamEmu.allowExternalInternet = true;
    liveProf.steamEmu.customBroadcasts      = {"127.0.0.1", "255.255.255.255"};

    const fs::path proofRoot = tempRoot / L"steam_lan_proof";
    const fs::path syncFile  = proofRoot / L"lobby_sync.txt";
    const fs::path logDir    = proofRoot / L"hook_logs";
    std::error_code ec;
    fs::create_directories(logDir, ec);

    struct LivePlayer {
        sf::InstanceWorkspace    ws;
        sf::SteamEmuDeployResult dep;
        fs::path                 outFile;
        PROCESS_INFORMATION      pi{};
        HANDLE                   hShm = nullptr;
        sf::HookConfig*          cfg  = nullptr;
        uint64_t                 steamId = 0;
        std::string              name;
    };
    LivePlayer players[2];
    players[0].steamId = 76561198000000001ULL;
    players[0].name    = "Player 1";
    players[1].steamId = 76561198000000002ULL;
    players[1].name    = "Player 2";

    bool allDeployed = true;
    for (int i = 0; i < 2; ++i) {
        const fs::path pRoot = proofRoot / (L"P" + std::to_wstring(i + 1));
        players[i].ws.rootDir        = pRoot;
        players[i].ws.gameLinkDir    = pRoot / L"game";
        players[i].ws.profileDir     = pRoot / L"_profile";
        players[i].ws.executablePath = players[i].ws.gameLinkDir / L"splitforge_dummy_target.exe";
        players[i].outFile           = pRoot / L"result.txt";
        fs::create_directories(players[i].ws.gameLinkDir, ec);
        fs::create_directories(players[i].ws.profileDir, ec);
        fs::copy_file(dummyExe, players[i].ws.executablePath, fs::copy_options::overwrite_existing, ec);

        players[i].dep = sf::SteamEmuManager::deploy_for_instance(
            liveSettings, liveProf, players[i].ws, 480, i, players[i].name, players[i].steamId);
        if (!players[i].dep.ok || !players[i].dep.usedColdClient) allDeployed = false;
    }
    SF_CHECK(allDeployed, "Deployed both Player 1 & Player 2 isolated ColdClient workspaces from built-in runtime\\steam");
    if (!allDeployed) return;

    // 4. Inicia OS DOIS processos suspensos, injeta splitforge_hook64.dll e depois retoma ao mesmo tempo!
    bool allLaunched = true;
    for (int i = 0; i < 2; ++i) {
        const std::wstring role = (i == 0) ? L"host" : L"guest";
        const std::wstring cmdLine = L"\"" + players[i].ws.executablePath.wstring() +
                                     L"\" --steam-lan-proof " + role + L" \"" + players[i].outFile.wstring() +
                                     L"\" \"" + syncFile.wstring() + L"\"";
        std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
        cmdBuf.push_back(L'\0');

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        if (!CreateProcessW(players[i].ws.executablePath.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE,
                            CREATE_SUSPENDED, nullptr, players[i].ws.gameLinkDir.c_str(), &si, &players[i].pi)) {
            allLaunched = false;
            continue;
        }

        const std::wstring shmName = sf::make_shared_mem_name(players[i].pi.dwProcessId);
        players[i].hShm = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(sf::HookConfig), shmName.c_str());
        players[i].cfg  = players[i].hShm
                              ? reinterpret_cast<sf::HookConfig*>(MapViewOfFile(players[i].hShm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(sf::HookConfig)))
                              : nullptr;
        if (!players[i].cfg) {
            allLaunched = false;
            continue;
        }

        auto* cfg = players[i].cfg;
        std::memset(static_cast<void*>(cfg), 0, sizeof(sf::HookConfig));
        cfg->magic              = sf::kIpcMagic;
        cfg->version            = sf::kIpcVersion;
        cfg->structSize         = sizeof(sf::HookConfig);
        cfg->flags              = sf::HookFlag_SteamColdClient | sf::HookFlag_MutexIsolate | sf::HookFlag_LanSocketBridge;
        cfg->hostPid            = GetCurrentProcessId();
        cfg->targetPid          = players[i].pi.dwProcessId;
        cfg->playerIndex        = static_cast<uint32_t>(i);
        cfg->playerCount        = 2;
        cfg->assignedXInputSlot = static_cast<int32_t>(i);
        cfg->steamAppId         = 480;
        sf::safe_wcscpy(cfg->steamClientDll64, sf::kMaxPathBuf, players[i].dep.deployedClient64.wstring());
        sf::safe_wcscpy(cfg->steamClientDll32, sf::kMaxPathBuf, players[i].dep.deployedClient32.wstring());
        sf::safe_wcscpy(cfg->steamPathDir,     sf::kMaxPathBuf, players[i].ws.gameLinkDir.wstring());
        sf::safe_wcscpy(cfg->steamExePath,     sf::kMaxPathBuf, (players[i].ws.gameLinkDir / L"steam.exe").wstring());
        sf::safe_wcscpy(cfg->logDir,           sf::kMaxPathBuf, logDir.wstring());
        sf::safe_wcscpy(cfg->instanceName,     64, (i == 0) ? L"ProofP1" : L"ProofP2");
        sf::safe_wcscpy(cfg->gameProfileId,    64, L"steam_lan_proof");

        std::string err;
        if (!sf::inject_hook_dll_suspended(players[i].pi.hProcess, players[i].pi.dwProcessId, hookDll, cfg, &err)) {
            std::cerr << "  [FAIL] inject P" << (i + 1) << ": " << err << "\n";
            allLaunched = false;
        }
    }
    SF_CHECK(allLaunched, "Injected splitforge_hook64.dll into BOTH suspended player processes cleanly");

    auto cleanup_players = [&](bool terminateFirst) {
        for (int i = 0; i < 2; ++i) {
            if (terminateFirst && players[i].pi.hProcess) TerminateProcess(players[i].pi.hProcess, 1);
            if (players[i].pi.hThread)  { CloseHandle(players[i].pi.hThread);  players[i].pi.hThread  = nullptr; }
            if (players[i].pi.hProcess) { CloseHandle(players[i].pi.hProcess); players[i].pi.hProcess = nullptr; }
            if (players[i].cfg)         { UnmapViewOfFile(players[i].cfg);     players[i].cfg         = nullptr; }
            if (players[i].hShm)        { CloseHandle(players[i].hShm);        players[i].hShm        = nullptr; }
        }
    };

    if (allLaunched) {
        // Retomada simultânea em rajada!
        for (int i = 0; i < 2; ++i) {
            ResumeThread(players[i].pi.hThread);
        }
        HANDLE waitH[2] = {players[0].pi.hProcess, players[1].pi.hProcess};
        const DWORD wr = WaitForMultipleObjects(2, waitH, TRUE, 18000);
        SF_CHECK(wr == WAIT_OBJECT_0, "Both live Steamworks ColdClient processes completed within timeout");
        cleanup_players(wr != WAIT_OBJECT_0);

        auto parse_kv = [](const fs::path& p) {
            std::map<std::string, std::string> kv;
            std::ifstream ifs(p);
            std::string line;
            while (std::getline(ifs, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                const auto eq = line.find('=');
                if (eq != std::string::npos) kv[line.substr(0, eq)] = line.substr(eq + 1);
            }
            return kv;
        };

        auto p1 = parse_kv(players[0].outFile);
        auto p2 = parse_kv(players[1].outFile);

        SF_CHECK(p1["REG_OPEN_OK"] == "1" && p1["REG_GET_W_OK"] == "1" && p1["REG_GET_A_OK"] == "1" &&
                 p2["REG_OPEN_OK"] == "1" && p2["REG_GET_W_OK"] == "1" && p2["REG_GET_A_OK"] == "1",
                 "Both processes resolved virtual SteamClientDll64 via RegOpenKeyExW, RegGetValueW, and RegGetValueA");
        SF_CHECK(p1["DLL_LOADED"] == "1" && p1["LOGGED_ON"] == "1" &&
                 p2["DLL_LOADED"] == "1" && p2["LOGGED_ON"] == "1",
                 "Both processes loaded built-in runtime\\steam\\steamclient64.dll and logged into SteamUser023");
        SF_CHECK(p1["STEAM_ID"] == "76561198000000001" && p2["STEAM_ID"] == "76561198000000002",
                 "Player 1 & Player 2 received DISTINCT isolated SteamIDs (" + p1["STEAM_ID"] + " vs " + p2["STEAM_ID"] + ")");
        SF_CHECK(p1["PERSONA"] == "Player 1" && p2["PERSONA"] == "Player 2",
                 "Player 1 & Player 2 received DISTINCT SteamFriends017 persona names (" + p1["PERSONA"] + " vs " + p2["PERSONA"] + ")");
        SF_CHECK(!p1["LOBBY_ID"].empty() && p1["LOBBY_ID"] != "0",
                 "Player 1 created a real SteamMatchmaking009 lobby (LobbyID=" + p1["LOBBY_ID"] + ")");
        SF_CHECK(p2["LOBBY_ID"] == p1["LOBBY_ID"] && p2["LOBBY_JOINED"] == "1",
                 "Player 2 DISCOVERED Player 1's exact lobby over localhost UDP and JOINED it!");
        SF_CHECK(p2["LOBBY_DATA"] == "LIVE_LAN_OK",
                 "Player 2 read replicated lobby metadata 'LIVE_LAN_OK' from Player 1");
        SF_CHECK(p1["MAX_MEMBERS_SEEN"] == "2" && p2["MAX_MEMBERS_SEEN"] == "2",
                 "BOTH Player 1 and Player 2 observed 2 live members in the shared Steam LAN lobby!");
    } else {
        cleanup_players(true);
    }
}

void test_directnet_zero_vpn_end_to_end_proof(const fs::path& tempRoot) {
    std::cout << "-- Test 11: SplitForge DirectNet (Zero-VPN Host-as-Server: STUN/UPnP/IPv6 + AES-256 Tunnel + Live Steam LAN & Photon) --\n";

    // 11A. Codec de convite (SF2 / SFP), detecção de CGNAT e sondagem de rede real e não destrutiva
    SF_CHECK(sf::DirectNat::is_cgnat_ipv4("100.110.59.248"), "Detected RFC 6598 ISP CGNAT IPv4 (100.64.0.0/10)");
    SF_CHECK(!sf::DirectNat::is_cgnat_ipv4("177.37.236.79"), "Public IPv4 not falsely flagged as CGNAT");

    sf::DirectInvite inv{};
    inv.hostIpv6      = "2804:29b8:5057:1a96:7cdf:335b:b300:6424";
    inv.hostIpv4      = "177.37.236.79";
    inv.v6Port        = 47590;
    inv.v4Port        = 53474;
    inv.hostLanIpv4   = "192.168.0.15";
    inv.sessionKeyHex = sf::DirectNat::generate_random_hex_key_128();
    inv.steamPort     = 47584;
    inv.photonPort    = 5058;
    inv.gamePort      = 2456;
    inv.accountOffset = 4;
    const std::string encSf2 = sf::DirectNat::encode_direct_invite(inv);
    sf::DirectInvite decSf2{};
    SF_CHECK(sf::DirectNat::decode_direct_invite(encSf2, decSf2) &&
             decSf2.hostIpv6 == inv.hostIpv6 && decSf2.hostIpv4 == inv.hostIpv4 &&
             decSf2.v6Port == 47590 && decSf2.v4Port == 53474 &&
             decSf2.sessionKeyHex == inv.sessionKeyHex && decSf2.gamePort == 2456 && decSf2.accountOffset == 4,
             "SF2 DirectNet invite code round-tripped losslessly");

    sf::PunchReturnCode pr{"2804::1", "177.1.2.3", 51000, 52000, "192.168.1.50"};
    sf::PunchReturnCode decPr{};
    SF_CHECK(sf::DirectNat::decode_punch_return(sf::DirectNat::encode_punch_return(pr), decPr) &&
             decPr.guestIpv6 == "2804::1" && decPr.v4Port == 52000,
             "SFP Hole-Punch return code round-tripped losslessly");

    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    const auto liveProbe = sf::DirectNat::probe_network(INVALID_SOCKET, 0, INVALID_SOCKET, 0, false);
    std::cout << "  [DirectNet Host Probe] " << liveProbe.summary
              << " (v6=" << (liveProbe.hasPublicIpv6 ? liveProbe.publicIpv6 : "none")
              << ", v4=" << (liveProbe.hasPublicIpv4 ? liveProbe.publicIpv4 : "none")
              << ", UPnP=" << (liveProbe.upnp.found ? liveProbe.upnp.gatewayName : "none") << ")\n";
    SF_CHECK(!liveProbe.localLanIpv4.empty(), "Real network probe detected primary LAN IPv4 (" + liveProbe.localLanIpv4 + ")");

    // 11B. Criptografia de transporte (AES-256-CBC com IV aleatório + Encrypt-then-MAC HMAC-SHA256) + rejeição de adulteração
    std::array<uint8_t, 32> encK{}, macK{};
    SF_CHECK(sf::direct_crypto_derive_keys(inv.sessionKeyHex, encK, macK), "Derived AES-256 + HMAC-SHA256 session keys");
    const std::string secretMsg = "SplitForge_DirectNet_ZeroVPN_Payload_Check_987654321";
    std::vector<uint8_t> sealed, opened;
    uint8_t outType = 0;
    SF_CHECK(sf::direct_crypto_seal(encK, macK, 0x10,
                                    reinterpret_cast<const uint8_t*>(secretMsg.data()), secretMsg.size(), sealed),
             "Sealed encrypted packet with random 16-byte IV + HMAC-SHA256");
    SF_CHECK(sf::direct_crypto_open(encK, macK, sealed.data(), sealed.size(), outType, opened) &&
             outType == 0x10 && std::string(opened.begin(), opened.end()) == secretMsg,
             "Opened & authenticated encrypted packet byte-for-byte");
    auto tampered = sealed;
    tampered[22] ^= 0x01;
    SF_CHECK(!sf::direct_crypto_open(encK, macK, tampered.data(), tampered.size(), outType, opened),
             "Tampered ciphertext rejected immediately by HMAC-SHA256 check");
    auto badMac = sealed;
    badMac.back() ^= 0x80;
    SF_CHECK(!sf::direct_crypto_open(encK, macK, badMac.data(), badMac.size(), outType, opened),
             "Tampered HMAC tag rejected immediately");

    // 11C. Inicia DirectTunnel REAIS de host e de convidado em portas do Steam TOTALMENTE ISOLADAS (47701 vs 47702!)
    //      para que P1 e P2 NÃO CONSIGAM conversar direto em localhost — 100% dos pacotes PRECISAM passar pelo nosso DirectTunnel criptografado!
    sf::DirectTunnel hostTunnel, guestTunnel;
    sf::DirectTunnelConfig hcfg;
    hcfg.tunnelPort             = 0;        // efêmera
    hcfg.steamPort              = 47701;    // Porta do Steam do host
    hcfg.photonNamePort         = 15158;
    hcfg.photonMasterPort       = 15155;
    hcfg.photonGamePort         = 15156;
    hcfg.photonTcpNamePort      = 14633;
    hcfg.photonTcpMasterPort    = 14630;
    hcfg.photonTcpGamePort      = 14631;
    hcfg.gamePort               = 47856;    // Testa uma porta direta de jogo TCP/UDP (como no Valheim)
    hcfg.probeExternalNat       = false;    // Prova de loopback IPv6 [::1] + IPv4 127.0.0.1
    hcfg.tryUpnpMap             = false;
    hcfg.deliverLocalBroadcast  = false;    // Estrito: entregar SOMENTE via porta-alvo em 127.0.0.1

    std::string dtErr;
    SF_CHECK(hostTunnel.start_host(hcfg, &dtErr), "Started DirectNet Host PC Server: " + dtErr);
    const auto hs0 = hostTunnel.get_status();
    sf::DirectInvite hostInv{};
    SF_CHECK(sf::DirectNat::decode_direct_invite(hs0.inviteCode, hostInv), "Host generated valid SF2 invite code");

    sf::DirectTunnelConfig gcfg;
    gcfg.steamPort              = 47702;    // Porta Steam DIFERENTE no Guest (prova ZERO interferência via localhost!)
    gcfg.photonNamePort         = 15158;
    gcfg.photonMasterPort       = 15155;
    gcfg.photonGamePort         = 15156;
    gcfg.photonTcpNamePort      = 14633;
    gcfg.photonTcpMasterPort    = 14630;
    gcfg.photonTcpGamePort      = 14631;
    gcfg.gamePort               = 47856;
    gcfg.probeExternalNat       = false;
    gcfg.tryUpnpMap             = false;
    gcfg.deliverLocalBroadcast  = false;
    gcfg.bindLocalhostGameProxy = false;

    SF_CHECK(guestTunnel.start_guest(hostInv, gcfg, &dtErr), "Started DirectNet Guest connecting to Host SF2: " + dtErr);

    // Aguarda até 3s pelo handshake autenticado e criptografado (via IPv6 [::1] ou IPv4)
    bool tunnelConnected = false;
    for (int i = 0; i < 60; ++i) {
        const auto gs = guestTunnel.get_status();
        const auto hs = hostTunnel.get_status();
        if (gs.connected && gs.localSlot == 2 && !hs.peers.empty() && hs.peers[0].connected) {
            tunnelConnected = true;
            break;
        }
        Sleep(50);
    }
    const auto gsConn = guestTunnel.get_status();
    SF_CHECK(tunnelConnected, "Guest authenticated & connected directly over encrypted DirectTunnel (" + gsConn.activeTransport + ")");

    // 11C-2. Prova multiplexação de stream TCP bidirecional de 32 KB sem perdas pelo único túnel UDP criptografado!
    if (tunnelConnected) {
        SOCKET echoListen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        BOOL reuse = TRUE;
        setsockopt(echoListen, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
        sockaddr_in ea{};
        ea.sin_family = AF_INET;
        ea.sin_port   = htons(47856);
        inet_pton(AF_INET, "127.0.0.1", &ea.sin_addr);
        const bool echoBound = (echoListen != INVALID_SOCKET &&
                                bind(echoListen, reinterpret_cast<sockaddr*>(&ea), sizeof(ea)) == 0 &&
                                listen(echoListen, 4) == 0);
        SF_CHECK(echoBound, "Started local Host TCP echo server on 127.0.0.1:47856");
        if (echoBound) {
            std::thread echoSrv([echoListen]() {
                SOCKET cli = accept(echoListen, nullptr, nullptr);
                if (cli != INVALID_SOCKET) {
                    char b[2048]{};
                    while (true) {
                        const int n = recv(cli, b, sizeof(b), 0);
                        if (n <= 0) break;
                        int sent = 0;
                        while (sent < n) {
                            const int w = send(cli, b + sent, n - sent, 0);
                            if (w <= 0) break;
                            sent += w;
                        }
                    }
                    closesocket(cli);
                }
                closesocket(echoListen);
            });

            // Guest conecta em 127.10.0.1:47856 -> passa pelo DirectTunnel UDP criptografado -> Host 127.0.0.1:47856!
            SOCKET cli = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            DWORD to = 4000;
            setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
            sockaddr_in gdst{};
            gdst.sin_family = AF_INET;
            gdst.sin_port   = htons(47856);
            inet_pton(AF_INET, "127.10.0.1", &gdst.sin_addr);
            const bool cOk = (cli != INVALID_SOCKET && connect(cli, reinterpret_cast<sockaddr*>(&gdst), sizeof(gdst)) == 0);
            SF_CHECK(cOk, "Guest TCP client connected to virtual Host 127.10.0.1:47856 through DirectTunnel");
            if (cOk) {
                std::vector<uint8_t> payload(32768);
                for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<uint8_t>((i * 37 + 13) & 0xFF);
                size_t sent = 0;
                while (sent < payload.size()) {
                    const int w = send(cli, reinterpret_cast<const char*>(payload.data() + sent),
                                       static_cast<int>(payload.size() - sent), 0);
                    if (w <= 0) break;
                    sent += static_cast<size_t>(w);
                }
                shutdown(cli, SD_SEND);
                std::vector<uint8_t> got;
                got.reserve(payload.size());
                uint8_t rb[2048]{};
                while (got.size() < payload.size()) {
                    const int r = recv(cli, reinterpret_cast<char*>(rb), sizeof(rb), 0);
                    if (r <= 0) break;
                    got.insert(got.end(), rb, rb + r);
                }
                SF_CHECK(got == payload, "32 KB bidirectional TCP stream echoed byte-for-byte losslessly over encrypted UDP DirectTunnel!");
            }
            if (cli != INVALID_SOCKET) closesocket(cli);
            if (echoSrv.joinable()) echoSrv.join();
        } else if (echoListen != INVALID_SOCKET) {
            closesocket(echoListen);
        }
    }

    // 11D. PROVA AO VIVO DEFINITIVA: DOIS PROCESSOS steamclient64.dll REAIS EM PORTAS ISOLADAS DIFERENTES (47701 vs 47702)
    //      CRIANDO, DESCOBRINDO E ENTRANDO NUM LOBBY STEAMWORKS REAL EXCLUSIVAMENTE PELA DIRECTNET CRIPTOGRAFADA!
    if (tunnelConnected) {
        wchar_t selfBuf[MAX_PATH * 2]{};
        GetModuleFileNameW(nullptr, selfBuf, MAX_PATH * 2);
        const fs::path binDir   = fs::path(selfBuf).parent_path();
        const fs::path hookDll  = binDir / L"splitforge_hook64.dll";
        const fs::path dummyExe = binDir / L"splitforge_dummy_target.exe";
        const fs::path dnRoot   = tempRoot / L"directnet_steam_proof";
        const fs::path syncFile = dnRoot / L"lobby_sync.txt";
        const fs::path logDir   = dnRoot / L"hook_logs";
        std::error_code ec;
        fs::create_directories(logDir, ec);

        struct DnPlayer {
            sf::InstanceWorkspace    ws;
            sf::SteamEmuDeployResult dep;
            fs::path                 outFile;
            PROCESS_INFORMATION      pi{};
            HANDLE                   hShm = nullptr;
            sf::HookConfig*          cfg  = nullptr;
            uint64_t                 steamId = 0;
            std::string              name;
            uint16_t                 steamPort = 0;
            uint16_t                 ctrlPort  = 0;
            std::string              peerVirtualIp;
        };
        DnPlayer dp[2];
        dp[0].steamId       = 76561198000000101ULL;
        dp[0].name          = "DirectHostP1";
        dp[0].steamPort     = 47701;
        dp[0].ctrlPort      = hostTunnel.control_rpc_port();
        dp[0].peerVirtualIp = "127.10.0.2";  // SOMENTE o IP virtual do DirectTunnel do Host para o Guest!

        dp[1].steamId       = 76561198000000105ULL;
        dp[1].name          = "RemoteFriendP2";
        dp[1].steamPort     = 47702;         // Porta DIFERENTE para que a descoberta direta via localhost seja IMPOSSÍVEL!
        dp[1].ctrlPort      = guestTunnel.control_rpc_port();
        dp[1].peerVirtualIp = "127.10.0.1";  // SOMENTE o IP virtual do DirectTunnel do Guest para o Host!

        bool deployed = true;
        for (int i = 0; i < 2; ++i) {
            sf::AppSettings s{};
            s.autoBroadcastLocalSubnets = false;
            s.remotePeerIps             = {dp[i].peerVirtualIp};

            sf::GameProfile p{};
            p.id                             = "directnet_steam";
            p.steamAppId                     = 480;
            p.steamEmu.enabled               = true;
            p.steamEmu.mode                  = "coldclient";
            p.steamEmu.listenPortBase        = dp[i].steamPort;
            p.steamEmu.allowExternalInternet = true;
            p.steamEmu.customBroadcasts      = {dp[i].peerVirtualIp};

            const fs::path pRoot = dnRoot / (L"P" + std::to_wstring(i + 1));
            dp[i].ws.rootDir        = pRoot;
            dp[i].ws.gameLinkDir    = pRoot / L"game";
            dp[i].ws.profileDir     = pRoot / L"_profile";
            dp[i].ws.executablePath = dp[i].ws.gameLinkDir / L"splitforge_dummy_target.exe";
            dp[i].outFile           = pRoot / L"result.txt";
            fs::create_directories(dp[i].ws.gameLinkDir, ec);
            fs::create_directories(dp[i].ws.profileDir, ec);
            fs::copy_file(dummyExe, dp[i].ws.executablePath, fs::copy_options::overwrite_existing, ec);
            dp[i].dep = sf::SteamEmuManager::deploy_for_instance(s, p, dp[i].ws, 480, i, dp[i].name, dp[i].steamId);
            if (!dp[i].dep.ok) deployed = false;
        }
        SF_CHECK(deployed, "Deployed isolated Host (47701) & Remote Friend (47702) Steamworks instances");

        bool launched = deployed;
        for (int i = 0; i < 2 && launched; ++i) {
            const std::wstring role = (i == 0) ? L"host" : L"guest";
            const std::wstring cmdLine = L"\"" + dp[i].ws.executablePath.wstring() +
                                         L"\" --steam-lan-proof " + role + L" \"" + dp[i].outFile.wstring() +
                                         L"\" \"" + syncFile.wstring() + L"\"";
            std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
            cmdBuf.push_back(L'\0');

            STARTUPINFOW si{};
            si.cb = sizeof(si);
            if (!CreateProcessW(dp[i].ws.executablePath.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE,
                                CREATE_SUSPENDED, nullptr, dp[i].ws.gameLinkDir.c_str(), &si, &dp[i].pi)) {
                launched = false;
                break;
            }
            const std::wstring shmName = sf::make_shared_mem_name(dp[i].pi.dwProcessId);
            dp[i].hShm = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(sf::HookConfig), shmName.c_str());
            dp[i].cfg  = dp[i].hShm ? reinterpret_cast<sf::HookConfig*>(MapViewOfFile(dp[i].hShm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(sf::HookConfig))) : nullptr;
            if (!dp[i].cfg) { launched = false; break; }

            auto* cfg = dp[i].cfg;
            std::memset(static_cast<void*>(cfg), 0, sizeof(sf::HookConfig));
            cfg->magic                = sf::kIpcMagic;
            cfg->version              = sf::kIpcVersion;
            cfg->structSize           = sizeof(sf::HookConfig);
            cfg->flags                = sf::HookFlag_SteamColdClient | sf::HookFlag_MutexIsolate | sf::HookFlag_LanSocketBridge;
            cfg->hostPid              = GetCurrentProcessId();
            cfg->targetPid            = dp[i].pi.dwProcessId;
            cfg->playerIndex          = static_cast<uint32_t>(i);
            cfg->playerCount          = 2;
            cfg->steamAppId           = 480;
            cfg->directTunnelCtrlPort = dp[i].ctrlPort;
            sf::safe_wcscpy(cfg->steamClientDll64, sf::kMaxPathBuf, dp[i].dep.deployedClient64.wstring());
            sf::safe_wcscpy(cfg->steamClientDll32, sf::kMaxPathBuf, dp[i].dep.deployedClient32.wstring());
            sf::safe_wcscpy(cfg->steamPathDir,     sf::kMaxPathBuf, dp[i].ws.gameLinkDir.wstring());
            sf::safe_wcscpy(cfg->steamExePath,     sf::kMaxPathBuf, (dp[i].ws.gameLinkDir / L"steam.exe").wstring());
            sf::safe_wcscpy(cfg->logDir,           sf::kMaxPathBuf, logDir.wstring());
            sf::safe_wcscpy(cfg->instanceName,     64, (i == 0) ? L"DirectHostP1" : L"RemoteFriendP2");
            sf::safe_wcscpy(cfg->gameProfileId,    64, L"directnet_steam");

            std::string injErr;
            if (!sf::inject_hook_dll_suspended(dp[i].pi.hProcess, dp[i].pi.dwProcessId, hookDll, cfg, &injErr)) {
                launched = false;
                break;
            }
        }
        SF_CHECK(launched, "Injected DirectNet TCP/UDP proxy + ColdClient hooks into both isolated Steamworks processes");

        auto cleanup_dp = [&](bool kill) {
            for (int i = 0; i < 2; ++i) {
                if (kill && dp[i].pi.hProcess) TerminateProcess(dp[i].pi.hProcess, 1);
                if (dp[i].pi.hThread)  { CloseHandle(dp[i].pi.hThread);  dp[i].pi.hThread  = nullptr; }
                if (dp[i].pi.hProcess) { CloseHandle(dp[i].pi.hProcess); dp[i].pi.hProcess = nullptr; }
                if (dp[i].cfg)         { UnmapViewOfFile(dp[i].cfg);     dp[i].cfg         = nullptr; }
                if (dp[i].hShm)        { CloseHandle(dp[i].hShm);        dp[i].hShm        = nullptr; }
            }
        };

        if (launched) {
            for (int i = 0; i < 2; ++i) ResumeThread(dp[i].pi.hThread);
            HANDLE wh[2] = {dp[0].pi.hProcess, dp[1].pi.hProcess};
            const DWORD wr = WaitForMultipleObjects(2, wh, TRUE, 18000);
            const long p1DirectRelays = dp[0].cfg ? dp[0].cfg->directTunnelRelays : 0;
            const long p2DirectRelays = dp[1].cfg ? dp[1].cfg->directTunnelRelays : 0;
            SF_CHECK(wr == WAIT_OBJECT_0, "Both isolated DirectNet Steamworks processes completed cleanly");
            cleanup_dp(wr != WAIT_OBJECT_0);

            auto parse_kv = [](const fs::path& p) {
                std::map<std::string, std::string> kv;
                std::ifstream ifs(p);
                std::string line;
                while (std::getline(ifs, line)) {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    const auto eq = line.find('=');
                    if (eq != std::string::npos) kv[line.substr(0, eq)] = line.substr(eq + 1);
                }
                return kv;
            };
            auto r1 = parse_kv(dp[0].outFile);
            auto r2 = parse_kv(dp[1].outFile);

            SF_CHECK(!r1["LOBBY_ID"].empty() && r1["LOBBY_ID"] != "0",
                     "DirectNet Host created real Steamworks lobby (" + r1["LOBBY_ID"] + ")");
            SF_CHECK(r2["LOBBY_ID"] == r1["LOBBY_ID"] && r2["LOBBY_JOINED"] == "1",
                     "Remote Friend on ISOLATED port 47702 discovered & JOINED Host's 47701 lobby EXCLUSIVELY via encrypted DirectTunnel!");
            SF_CHECK(r2["LOBBY_DATA"] == "LIVE_LAN_OK",
                     "Remote Friend received replicated Steamworks lobby data through DirectTunnel (zero VPN!)");
            SF_CHECK(r1["MAX_MEMBERS_SEEN"] == "2" && r2["MAX_MEMBERS_SEEN"] == "2",
                     "BOTH Host & Remote Friend saw 2 live Steamworks members across encrypted DirectTunnel!");
            SF_CHECK((p1DirectRelays + p2DirectRelays) >= 1,
                     "HookFlag_LanSocketBridge dynamically proxied ephemeral Steamworks TCP connect(127.10.0.x) via DirectNet RPC (" +
                         std::to_string(p1DirectRelays + p2DirectRelays) + " stream(s))");
        } else {
            cleanup_dp(true);
        }

        // 11E. Cliente Photon ao vivo autenticando e recebendo 127.10.0.1:15155 EXCLUSIVAMENTE pelo DirectTunnel criptografado!
        sf::photon::PhotonLocalServer photonSrv;
        sf::photon::PhotonServerConfig pcfg;
        pcfg.nameServerPort   = 15158;
        pcfg.masterServerPort = 15155;
        pcfg.gameServerPort   = 15156;
        pcfg.enableTcp        = true;
        pcfg.tcpNamePort      = 14633;
        pcfg.tcpMasterPort    = 14630;
        pcfg.tcpGamePort      = 14631;
        std::string pErr;
        SF_CHECK(photonSrv.start(pcfg, &pErr), "Started Host PhotonLocalServer for DirectNet remote-friend proof: " + pErr);
        if (photonSrv.is_running()) {
            // Conecta o cliente TCP Photon do Guest em 127.10.0.1:14633 -> atravessa o DirectTunnel criptografado -> Host 127.0.0.1:14633!
            SOCKET ts = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            DWORD toMs = 2500;
            setsockopt(ts, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&toMs), sizeof(toMs));
            sockaddr_in pa{};
            pa.sin_family = AF_INET;
            pa.sin_port   = htons(14633);
            inet_pton(AF_INET, "127.10.0.1", &pa.sin_addr);
            const bool pConn = (ts != INVALID_SOCKET && connect(ts, reinterpret_cast<sockaddr*>(&pa), sizeof(pa)) == 0);
            SF_CHECK(pConn, "Guest Photon TCP client connected to virtual Host 127.10.0.1:14633 through encrypted DirectTunnel");
            if (pConn) {
                const uint8_t ping5[5] = {0xF0, 0xAA, 0xBB, 0xCC, 0xDD};
                send(ts, reinterpret_cast<const char*>(ping5), 5, 0);
                uint8_t pong9[9]{};
                const int pn = recv(ts, reinterpret_cast<char*>(pong9), 9, MSG_WAITALL);
                SF_CHECK(pn == 9 && pong9[0] == 0xF0 && pong9[5] == 0xAA && pong9[8] == 0xDD,
                         "Photon TCP 0xF0 Ping/Pong succeeded across encrypted DirectTunnel (zero VPN!)");
            }
            if (ts != INVALID_SOCKET) closesocket(ts);

            // Também verifica o eco UDP 0x7D do RegionPinger do Photon via Guest 127.10.0.1:15155 -> DirectTunnel -> Host 15155!
            SOCKET us = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            setsockopt(us, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&toMs), sizeof(toMs));
            sockaddr_in ua{};
            ua.sin_family = AF_INET;
            ua.sin_port   = htons(15155);
            inet_pton(AF_INET, "127.10.0.1", &ua.sin_addr);
            uint8_t probe16[16] = {0x7D,0x7D,0x7D,0x7D,0x7D,0x7D,0x7D,0x7D,0x7D,0x7D,0x7D,0x7D,9,8,7,6};
            sendto(us, reinterpret_cast<const char*>(probe16), 16, 0, reinterpret_cast<sockaddr*>(&ua), sizeof(ua));
            uint8_t echo[32]{};
            const int en = recvfrom(us, reinterpret_cast<char*>(echo), sizeof(echo), 0, nullptr, nullptr);
            SF_CHECK(en == 16 && std::memcmp(echo, probe16, 16) == 0,
                     "Photon UDP RegionPinger 0x7D echoed through encrypted DirectTunnel (zero VPN!)");
            closesocket(us);
            photonSrv.stop();
        }
    }

    const auto finalHost = hostTunnel.get_status();
    const auto finalGuest = guestTunnel.get_status();
    SF_CHECK(finalHost.encryptedRxPkts >= 10 && finalGuest.encryptedRxPkts >= 10 &&
             finalHost.droppedAuthPkts == 0 && finalGuest.droppedAuthPkts == 0,
             "DirectTunnel exchanged " + std::to_string(finalHost.encryptedRxPkts + finalGuest.encryptedRxPkts) +
                 " authenticated AES-256+HMAC packets with 0 auth drops");

    guestTunnel.stop();
    hostTunnel.stop();
    WSACleanup();
}

void test_library_hygiene_art_and_external_discovery(const fs::path& tempRoot) {
    std::cout << "-- Test 12: Ghost Game Removal, Main EXE Selection, Steam 2025/2026 Hash Art & External Downloads --\n";

    const fs::path mockLib = tempRoot / L"MockSteamLib";
    const fs::path common  = mockLib / L"steamapps" / L"common";
    fs::create_directories(common);

    // 12A. Pastas fantasmas desinstaladas (modengine2_launcher.exe com 0 byte e tokeer_launcher.exe com 85KB) DEVEM ser rejeitadas!
    const fs::path ghostElden = common / L"ELDEN RING";
    fs::create_directories(ghostElden / L"Game");
    { std::ofstream(ghostElden / L"Game" / L"modengine2_launcher.exe", std::ios::binary); }  // 0 bytes!
    SF_CHECK(sf::pick_main_executable(ghostElden).empty(),
             "Rejected 0-byte leftover ELDEN RING modengine2_launcher.exe");

    const fs::path ghostWukong = common / L"BlackMythWukong";
    fs::create_directories(ghostWukong / L"b1" / L"Saved" / L"SaveGames");
    write_minimal_pe_exe(ghostWukong / L"tokeer_launcher.exe", true, 85504);
    SF_CHECK(sf::pick_main_executable(ghostWukong).empty(),
             "Rejected leftover uninstalled BlackMythWukong tokeer_launcher.exe");

    // .acf desinstalado (StateFlags=2, sem o bit 4 StateFullyInstalled) DEVE ser rejeitado!
    const fs::path uninstDir = common / L"UninstalledGame";
    write_minimal_pe_exe(uninstDir / L"UninstalledGame.exe", true, 4096);
    const fs::path uninstAcf = mockLib / L"steamapps" / L"appmanifest_999999.acf";
    {
        std::ofstream ofs(uninstAcf);
        ofs << "\"AppState\"\n{\n\t\"appid\"\t\"999999\"\n\t\"name\"\t\"Ghost ACF\"\n"
               "\t\"StateFlags\"\t\"2\"\n\t\"installdir\"\t\"UninstalledGame\"\n}\n";
    }
    sf::GameEntry ghostEnt{};
    SF_CHECK(!sf::GameLibrary::parse_app_manifest_acf(uninstAcf, mockLib, ghostEnt),
             "Rejected Steam ACF manifest with StateFlags=2 (not fully installed)");

    // 12B. Regressão do Counter-Strike 2: cfg\RobloxPlayerInstaller e vconsole2 NUNCA podem vencer game\bin\win64\cs2.exe!
    const fs::path mockCs2 = common / L"Counter-Strike Global Offensive";
    write_minimal_pe_exe(mockCs2 / L"game" / L"csgo" / L"cfg" / L"RobloxPlayerInstaller-DPHCRPP2HQ.exe", true, 65536);
    write_minimal_pe_exe(mockCs2 / L"game" / L"bin" / L"win64" / L"vconsole2.exe", true, 49152);
    write_minimal_pe_exe(mockCs2 / L"game" / L"bin" / L"win64" / L"cs2.exe", true, 16384);
    const fs::path cs2Picked = sf::pick_main_executable(mockCs2);
    SF_CHECK(sf::to_lower_ascii(sf::wide_to_utf8(cs2Picked.filename().wstring())) == "cs2.exe",
             "CS2 picked game\\bin\\win64\\cs2.exe instead of RobloxPlayerInstaller or vconsole2");

    // 12C. Resolvedor de arte do librarycache\<appId>\<40-hex>\ com hash do Steam 2025/2026 (logo, hero, header, ícone 32x32, SEM blur, SEM 480)
    const fs::path mockCache = tempRoot / L"MockLibraryCache";
    const fs::path app352    = mockCache / L"3527290";
    fs::create_directories(app352 / L"d75184257596a3d2b402c58db0ef28844804e952");
    fs::create_directories(app352 / L"7df31d9d967539cfcb161cea0a69edca82f04cdb");
    fs::create_directories(app352 / L"31bac6b2eccf09b368f5e95ce510bae2baf3cfcd");
    const std::string dummyImg(128, 'X');
    { std::ofstream(app352 / L"b3a992fd5991bd2f4c956d58e062b0ce2988d6cd.jpg", std::ios::binary) << dummyImg; }
    { std::ofstream(app352 / L"d75184257596a3d2b402c58db0ef28844804e952" / L"library_hero_blur.jpg", std::ios::binary) << dummyImg; }
    { std::ofstream(app352 / L"d75184257596a3d2b402c58db0ef28844804e952" / L"library_hero.jpg", std::ios::binary) << dummyImg; }
    { std::ofstream(app352 / L"7df31d9d967539cfcb161cea0a69edca82f04cdb" / L"logo.png", std::ios::binary) << dummyImg; }
    { std::ofstream(app352 / L"31bac6b2eccf09b368f5e95ce510bae2baf3cfcd" / L"library_header.jpg", std::ios::binary) << dummyImg; }

    const auto art352 = sf::find_steam_art(3527290, {mockCache}, /*checkRegistryIcon=*/false);
    SF_CHECK(art352.heroPath.filename() == L"library_hero.jpg", "Resolved Steam 2025/2026 hashed library_hero.jpg (ignored blur)");
    SF_CHECK(art352.logoPath.filename() == L"logo.png", "Resolved Steam 2025/2026 hashed logo.png");
    SF_CHECK(art352.headerPath.filename() == L"library_header.jpg", "Resolved Steam 2025/2026 hashed library_header.jpg");
    SF_CHECK(art352.iconPath.filename() == L"b3a992fd5991bd2f4c956d58e062b0ce2988d6cd.jpg", "Resolved Steam 32x32 hex icon");

    const fs::path app480 = mockCache / L"480";
    fs::create_directories(app480);
    { std::ofstream(app480 / L"library_hero.jpg", std::ios::binary) << dummyImg; }
    { std::ofstream(app480 / L"logo.png", std::ios::binary) << dummyImg; }
    const auto art480 = sf::find_steam_art(480, {mockCache}, false);
    SF_CHECK(art480.heroPath.empty() && art480.logoPath.empty() && art480.iconPath.empty(),
             "Blocked Spacewar AppID 480 from ever loading wrong Steam art");

    // 12D. Jogos externos baixados: Black Ops 2 (t6mp/t6zm), DB Sparking (Unreal + OnlineFix.ini RealAppId), Xbox/Game Pass
    const fs::path extRoot = tempRoot / L"MockExternalDownloads";
    const fs::path mockBo2 = extRoot / L"Call of Duty Black Ops II";
    fs::create_directories(mockBo2 / L"zone" / L"all");
    write_minimal_pe_exe(mockBo2 / L"t6mp.exe", false, 8192);
    write_minimal_pe_exe(mockBo2 / L"t6zm.exe", false, 8192);
    { std::ofstream(mockBo2 / L"binkw32.dll") << "BINK"; }
    { std::ofstream(mockBo2 / L"steam_appid.txt") << "202990\n"; }
    const fs::path bo2Exe = sf::pick_main_executable(mockBo2);
    SF_CHECK(sf::to_lower_ascii(sf::wide_to_utf8(bo2Exe.filename().wstring())) == "t6mp.exe",
             "External Black Ops 2 picked t6mp.exe");
    SF_CHECK(sf::has_real_game_fingerprint(mockBo2, bo2Exe, true),
             "External Black Ops 2 passed strict game fingerprint");
    SF_CHECK(sf::detect_steam_appid_from_folder(mockBo2, bo2Exe) == 202990u,
             "External Black Ops 2 resolved Steam AppID 202990 from steam_appid.txt");

    const fs::path mockSpark = extRoot / L"DB Sparking";
    fs::create_directories(mockSpark / L"Engine" / L"Binaries");
    fs::create_directories(mockSpark / L"_Redist");
    write_minimal_pe_exe(mockSpark / L"_Redist" / L"oalinst.exe", false, 16384);
    write_minimal_pe_exe(mockSpark / L"SparkingZERO.exe", true, 4096);
    write_minimal_pe_exe(mockSpark / L"SparkingZERO" / L"Binaries" / L"Win64" / L"SparkingZERO-Win64-Shipping.exe", true, 65536);
    {
        std::ofstream(mockSpark / L"SparkingZERO" / L"Binaries" / L"Win64" / L"OnlineFix.ini")
            << "[Main]\nRealAppId=1790600\nFakeAppId=480\n";
    }
    const fs::path sparkExe = sf::pick_main_executable(mockSpark);
    SF_CHECK(sf::to_lower_ascii(sf::wide_to_utf8(sparkExe.filename().wstring())) == "sparkingzero-win64-shipping.exe",
             "External Unreal DB Sparking picked SparkingZERO-Win64-Shipping.exe (ignored _Redist)");
    SF_CHECK(sf::detect_steam_appid_from_folder(mockSpark, sparkExe) == 1790600u,
             "External DB Sparking read RealAppId=1790600 from Binaries\\Win64\\OnlineFix.ini (not 480!)");
    SF_CHECK(sf::find_preferred_icon_exe(mockSpark, sparkExe).filename() == L"SparkingZERO.exe",
             "Unreal icon resolver preferred root SparkingZERO.exe for custom sidebar icon");

    const fs::path mockXbox = extRoot / L"Roblox";
    fs::create_directories(mockXbox / L"Content");
    { std::ofstream(mockXbox / L"Content" / L"MicrosoftGame.config") << "<Game/>"; }
    write_minimal_pe_exe(mockXbox / L"Content" / L"gamelaunchhelper.exe", true, 4096);
    write_minimal_pe_exe(mockXbox / L"Content" / L"RobloxPlayerBeta.exe", true, 32768);
    const fs::path xboxExe = sf::pick_main_executable(mockXbox);
    SF_CHECK(sf::to_lower_ascii(sf::wide_to_utf8(xboxExe.filename().wstring())) == "robloxplayerbeta.exe",
             "Xbox/Game Pass layout descended into Content\\ and picked RobloxPlayerBeta.exe (skipped gamelaunchhelper)");

    // 12E. customScanFolder direto de jogo único (+ Pasta direto no Black Ops 2) e filtragem de hiddenGameIds
    sf::GameLibrary lib;
    sf::AppSettings st;
    st.autoScanExternalGames = false;
    st.customScanFolders.push_back(mockBo2);
    st.customScanFolders.push_back(mockSpark);
    const auto foundBoth = lib.scan_all_games(st, tempRoot / L"ext_cache_1.json", true);
    bool gotBo2 = false, gotSpark = false;
    std::string bo2Id;
    for (const auto& g : foundBoth) {
        if (g.name == "Call of Duty Black Ops II" && g.steamAppId == 202990u) { gotBo2 = true; bo2Id = g.id; }
        if (g.name == "DB Sparking" && g.steamAppId == 1790600u && g.hasOnlineFix && g.engineHint == "unreal") gotSpark = true;
    }
    SF_CHECK(gotBo2 && gotSpark, "Direct +Pasta single-game folders discovered both Black Ops 2 and DB Sparking cleanly");

    st.hiddenGameIds.push_back(bo2Id);
    const auto afterHide = lib.scan_all_games(st, tempRoot / L"ext_cache_1.json", false);
    bool bo2StillPresent = false;
    for (const auto& g : afterHide) if (g.id == bo2Id) bo2StillPresent = true;
    SF_CHECK(!bo2StillPresent, "hiddenGameIds cleanly hid the specified game without breaking cache");
}

void write_pe_with_sections(const fs::path& p, bool hasBindEp) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::vector<uint8_t> buf(4096, 0);
    buf[0] = 'M';
    buf[1] = 'Z';
    const uint32_t peOff = 0x80;
    std::memcpy(buf.data() + 0x3C, &peOff, sizeof(peOff));
    buf[peOff + 0] = 'P';
    buf[peOff + 1] = 'E';
    IMAGE_FILE_HEADER coff{};
    coff.Machine              = IMAGE_FILE_MACHINE_AMD64;
    coff.NumberOfSections     = hasBindEp ? 2 : 1;
    coff.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64);
    std::memcpy(buf.data() + peOff + 4, &coff, sizeof(coff));

    IMAGE_OPTIONAL_HEADER64 opt{};
    opt.Magic               = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
    opt.AddressOfEntryPoint = hasBindEp ? 0x2010u : 0x1010u;
    std::memcpy(buf.data() + peOff + 4 + sizeof(coff), &opt, sizeof(opt));

    const size_t secOff = peOff + 4 + sizeof(coff) + sizeof(opt);
    IMAGE_SECTION_HEADER s0{};
    std::memcpy(s0.Name, ".text", 5);
    s0.Misc.VirtualSize = 0x800;
    s0.VirtualAddress   = 0x1000;
    s0.SizeOfRawData    = 0x200;
    s0.PointerToRawData = 0x400;
    std::memcpy(buf.data() + secOff, &s0, sizeof(s0));

    if (hasBindEp) {
        IMAGE_SECTION_HEADER s1{};
        std::memcpy(s1.Name, ".bind", 5);
        s1.Misc.VirtualSize = 0x800;
        s1.VirtualAddress   = 0x2000;
        s1.SizeOfRawData    = 0x200;
        s1.PointerToRawData = 0x600;
        std::memcpy(buf.data() + secOff + sizeof(s1), &s1, sizeof(s1));
    }

    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
}

void test_steamstub_drm_eos_and_inplace_workspace(const fs::path& tempRoot) {
    std::cout << "-- Test 13: SteamStub (.bind) Detection, Safe In-Place Workspace & RedpointEOS Detection --\n";

    // 13A. Detecção de .bind em PE sintético vs PE limpo só com .text
    const fs::path cleanExe = tempRoot / L"CleanGame" / L"CleanGame.exe";
    const fs::path stubDir  = tempRoot / L"StubEosGame";
    const fs::path stubExe  = stubDir / L"StubEosGame" / L"Binaries" / L"Win64" / L"StubEosGame-Win64-Shipping.exe";
    write_pe_with_sections(cleanExe, false);
    write_pe_with_sections(stubExe, true);
    fs::create_directories(stubDir / L"Engine" / L"Binaries" / L"ThirdParty" / L"Steamworks" / L"Steamv157" / L"Win64");
    fs::create_directories(stubDir / L"StubEosGame" / L"Binaries" / L"Win64" / L"RedpointEOS");
    { std::ofstream(stubDir / L"Engine" / L"Binaries" / L"ThirdParty" / L"Steamworks" / L"Steamv157" / L"Win64" / L"steam_api64.dll") << "API"; }
    { std::ofstream(stubDir / L"StubEosGame" / L"Binaries" / L"Win64" / L"RedpointEOS" / L"EOSSDK-Win64-Shipping.dll") << "EOS"; }
    const fs::path sentinelData = stubDir / L"DO_NOT_DELETE.pak";
    { std::ofstream(sentinelData) << "IMPORTANT_GAME_DATA"; }

    SF_CHECK(!sf::detect_steamstub_drm(cleanExe), "Clean .text PE is NOT flagged as SteamStub DRM");
    SF_CHECK(sf::detect_steamstub_drm(stubExe), "PE with EP inside .bind section IS detected as SteamStub DRM");

    // 13B. Varredura completa via customScanFolders detecta hasSteamStubDrm + hasEosSdk + perfil padrão escolhe sozinho o modo seguro in-place!
    sf::GameLibrary lib;
    sf::AppSettings scanSet;
    scanSet.autoScanExternalGames = false;
    scanSet.customScanFolders.push_back(stubDir);
    const auto scanned = lib.scan_all_games(scanSet, tempRoot / L"stub_cache.json", true);
    sf::GameEntry stubGame{};
    bool foundStub = false;
    for (const auto& g : scanned) {
        if (g.name == "StubEosGame") { stubGame = g; foundStub = true; break; }
    }
    SF_CHECK(foundStub && stubGame.hasSteamStubDrm && stubGame.hasEosSdk && stubGame.hasCloudNetSdk && stubGame.engineHint == "unreal",
             "Scanner detected hasSteamStubDrm=true, hasEosSdk=true (RedpointEOS), and engine=unreal");

    stubGame.steamAppId = 1374490u;
    const auto autoProf = sf::ProfileManager::make_default_profile_for_game(stubGame);
    SF_CHECK(!autoProf.steamEmu.enabled && !autoProf.steamEmu.requireSteamClosed && autoProf.workspace.launchInPlace,
             "Default profile for SteamStub (.bind) game disables ColdClient & enables launchInPlace (prevents error 3:0000065432)");

    // 13C. Workspace in-place cria saves _profile isolados SEM realocar o exe, e a limpeza NUNCA toca nos arquivos reais do jogo!
    sf::InstanceWorkspace ws{};
    std::string err;
    SF_CHECK(sf::WorkspaceBuilder::build_instance_workspace(stubDir, stubExe, autoProf, tempRoot / L"InPlaceInstances", 0, ws, &err),
             "Built in-place workspace for SteamStub game");
    SF_CHECK(ws.inPlace && ws.executablePath == stubExe && ws.gameLinkDir == stubDir && fs::is_directory(ws.localAppDataDir),
             "In-place workspace keeps real executablePath & creates isolated _profile\\AppData\\Local");
    SF_CHECK(sf::WorkspaceBuilder::cleanup_workspace(ws, /*keepPlayerSaves=*/false, &err),
             "Cleaned up in-place workspace safely");
    SF_CHECK(fs::exists(sentinelData) && fs::exists(stubExe),
             "CRITICAL: In-place cleanup NEVER deleted or modified any file in real game install directory!");

    // 13D. Preflight avisa quando o ColdClient é forçado em um binário com .bind e mostra o aviso de EOS
    auto badProf = autoProf;
    badProf.steamEmu.enabled = true;
    const auto rep = sf::PreflightChecker::run_checks(stubGame, badProf, scanSet, get_exe_dir() / L"splitforge_hook64.dll", 2, false);
    bool sawStubWarn = false, sawEosNotice = false;
    for (const auto& it : rep.items) {
        if (it.title.find("SteamStub") != std::string::npos && it.severity == sf::CheckSeverity::Warning) sawStubWarn = true;
        if (it.title.find("EOS") != std::string::npos) sawEosNotice = true;
    }
    SF_CHECK(sawStubWarn && sawEosNotice, "Preflight warned about SteamStub 3:0000065432 conflict & RedpointEOS login requirement");

    // 13E. Checagem somente leitura no host contra o RSDragonwilds real, se estiver instalado nesta máquina
    const fs::path realRsd = L"D:\\SteamLibrary\\steamapps\\common\\RSDragonwilds\\RSDragonwilds\\Binaries\\Win64\\RSDragonwilds-Win64-Shipping.exe";
    std::error_code ec;
    if (fs::exists(realRsd, ec)) {
        SF_CHECK(sf::detect_steamstub_drm(realRsd), "Verified real host RSDragonwilds-Win64-Shipping.exe has SteamStub .bind section");
    }
}

void test_nucleus_universal_multiplayer_suite(const fs::path& tempRoot) {
    std::cout << "-- Test 14: Nucleus-Inspired Universal Multiplayer (Virtual Loopback IP 127.0.0.2, Identity Isolation, Source/Godot/CoD Profiles & GOG SDK) --\n";

    // 14A. Prova de injeção de DLL ao vivo para HookFlag_IdentityIsolate + HookFlag_VirtualLoopbackIp
    wchar_t selfBuf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, selfBuf, MAX_PATH * 2);
    const fs::path binDir   = fs::path(selfBuf).parent_path();
    const fs::path hookDll  = binDir / L"splitforge_hook64.dll";
    const fs::path dummyExe = binDir / L"splitforge_dummy_target.exe";
    const fs::path proofDir = tempRoot / L"vip_id_proof";
    const fs::path logDir   = proofDir / L"logs";
    const fs::path outFile  = proofDir / L"result.txt";
    std::error_code ec;
    fs::create_directories(logDir, ec);

    WSADATA wsa{};
    const bool wsaOk = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    SF_CHECK(wsaOk, "WSAStartup succeeded for Test 14 live socket proof");

    if (wsaOk) {
        // Faz bind do listener TCP do Host em 127.0.0.1:0 (efêmera) para observar o IP de origem real do peer no kernel no accept()
        SOCKET hostListen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in hla{};
        hla.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &hla.sin_addr);
        hla.sin_port = 0;
        uint16_t hostTcpPort = 0;
        bool hostReady = (hostListen != INVALID_SOCKET &&
                          bind(hostListen, reinterpret_cast<const sockaddr*>(&hla), sizeof(hla)) == 0 &&
                          listen(hostListen, 4) == 0);
        if (hostReady) {
            int alen = sizeof(hla);
            getsockname(hostListen, reinterpret_cast<sockaddr*>(&hla), &alen);
            hostTcpPort = ntohs(hla.sin_port);
        }

        // Segura 127.0.0.1:<sharedBindPort> EXCLUSIVAMENTE para que um bind(0.0.0.0:<sharedBindPort>) cru falhe, a não ser que seja reescrito para 127.0.0.2!
        SOCKET exclusiveHold = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        uint16_t sharedBindPort = 0;
        bool holdReady = false;
        if (exclusiveHold != INVALID_SOCKET) {
            BOOL excl = TRUE;
            setsockopt(exclusiveHold, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
            sockaddr_in ea{};
            ea.sin_family = AF_INET;
            inet_pton(AF_INET, "127.0.0.1", &ea.sin_addr);
            ea.sin_port = 0;
            if (bind(exclusiveHold, reinterpret_cast<const sockaddr*>(&ea), sizeof(ea)) == 0 &&
                listen(exclusiveHold, 1) == 0) {
                int elen = sizeof(ea);
                getsockname(exclusiveHold, reinterpret_cast<sockaddr*>(&ea), &elen);
                sharedBindPort = ntohs(ea.sin_port);
                holdReady = (sharedBindPort != 0);
            }
        }
        SF_CHECK(hostReady && holdReady, "Bound Host TCP acceptor and exclusive 127.0.0.1 port holder");

        if (hostReady && holdReady) {
            std::string acceptedPeerIp;
            std::string acceptedPayload;
            std::thread acceptThr([hostListen, &acceptedPeerIp, &acceptedPayload]() {
                fd_set rfds{};
                FD_ZERO(&rfds);
                FD_SET(hostListen, &rfds);
                timeval tv{6, 0};
                if (select(0, &rfds, nullptr, nullptr, &tv) > 0) {
                    sockaddr_in peer{};
                    int plen = sizeof(peer);
                    SOCKET cli = accept(hostListen, reinterpret_cast<sockaddr*>(&peer), &plen);
                    if (cli != INVALID_SOCKET) {
                        char ipBuf[64]{};
                        if (inet_ntop(AF_INET, &peer.sin_addr, ipBuf, sizeof(ipBuf))) {
                            acceptedPeerIp = ipBuf;
                        }
                        char rx[64]{};
                        const int n = recv(cli, rx, sizeof(rx) - 1, 0);
                        if (n > 0) acceptedPayload.assign(rx, static_cast<size_t>(n));
                        closesocket(cli);
                    }
                }
            });

            const std::wstring cmdLine = L"\"" + dummyExe.wstring() + L"\" --identity-vip-proof \"" +
                                         outFile.wstring() + L"\" " + std::to_wstring(hostTcpPort) +
                                         L" " + std::to_wstring(sharedBindPort);
            std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
            cmdBuf.push_back(L'\0');

            STARTUPINFOW si{};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};
            const bool created = CreateProcessW(dummyExe.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE,
                                                CREATE_SUSPENDED, nullptr, proofDir.c_str(), &si, &pi) != FALSE;
            SF_CHECK(created, "Launched suspended dummy target for Virtual Loopback IP + Identity proof");

            if (created) {
                const std::wstring shmName = sf::make_shared_mem_name(pi.dwProcessId);
                HANDLE hShm = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(sf::HookConfig), shmName.c_str());
                auto* cfg = hShm ? reinterpret_cast<sf::HookConfig*>(MapViewOfFile(hShm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(sf::HookConfig))) : nullptr;
                SF_CHECK(cfg != nullptr, "Mapped IPC v10 HookConfig shared memory for Player 2");

                LONG virtualIpBinds = 0;
                LONG identitySpoofs = 0;
                if (cfg) {
                    std::memset(static_cast<void*>(cfg), 0, sizeof(sf::HookConfig));
                    cfg->magic                = sf::kIpcMagic;
                    cfg->version              = sf::kIpcVersion;
                    cfg->structSize           = sizeof(sf::HookConfig);
                    cfg->flags                = sf::HookFlag_LanSocketBridge | sf::HookFlag_VirtualLoopbackIp | sf::HookFlag_IdentityIsolate;
                    cfg->hostPid              = GetCurrentProcessId();
                    cfg->targetPid            = pi.dwProcessId;
                    cfg->playerIndex          = 1;  // Jogador 2 -> 127.0.0.2 e SplitForge-P2
                    cfg->playerCount          = 2;
                    cfg->virtualLoopbackIpNet = htonl(0x7F000002u);  // 127.0.0.2
                    sf::safe_wcscpy(cfg->instanceName, 64, L"Player2");
                    sf::safe_wcscpy(cfg->logDir, sf::kMaxPathBuf, logDir.wstring());
                    sf::safe_wcscpy(cfg->gameProfileId, 64, L"test_vip_identity");

                    std::string injErr;
                    const bool injected = sf::inject_hook_dll_suspended(pi.hProcess, pi.dwProcessId, hookDll, cfg, &injErr);
                    SF_CHECK(injected, "Injected splitforge_hook64.dll with Identity + VirtualLoopbackIp flags: " + injErr);

                    ResumeThread(pi.hThread);
                    const DWORD wr = WaitForSingleObject(pi.hProcess, 8000);
                    SF_CHECK(wr == WAIT_OBJECT_0, "Injected Player 2 process exited cleanly");
                    if (wr != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);

                    virtualIpBinds = cfg->virtualIpBinds;
                    identitySpoofs = cfg->identitySpoofs;
                    UnmapViewOfFile(cfg);
                }
                if (hShm) CloseHandle(hShm);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);

                acceptThr.join();

                std::map<std::string, std::string> kv;
                {
                    std::ifstream ifs(outFile);
                    std::string line;
                    while (std::getline(ifs, line)) {
                        if (!line.empty() && line.back() == '\r') line.pop_back();
                        const auto eq = line.find('=');
                        if (eq != std::string::npos) kv[line.substr(0, eq)] = line.substr(eq + 1);
                    }
                }

                SF_CHECK(kv["USER_W"] == "Player2" && kv["USER_A"] == "Player2",
                         "GetUserNameW & GetUserNameA isolated to 'Player2' (" + kv["USER_W"] + "/" + kv["USER_A"] + ")");
                SF_CHECK(kv["PC_W"] == "SplitForge-P2" && kv["PC_EX_W"] == "SplitForge-P2" && kv["HOSTNAME"] == "SplitForge-P2",
                         "GetComputerNameW, GetComputerNameExW & gethostname isolated to 'SplitForge-P2'");
                SF_CHECK(kv["BIND_OK"] == "1" && kv["BOUND_IP"] == "127.0.0.2" && kv["BOUND_PORT"] == std::to_string(sharedBindPort),
                         "Native ForceBindIP bound INADDR_ANY:" + std::to_string(sharedBindPort) +
                         " to 127.0.0.2 with ZERO collision against exclusive 127.0.0.1 holder!");
                SF_CHECK(kv["TCP_CONNECT_OK"] == "1" && acceptedPeerIp == "127.0.0.2" && acceptedPayload == "SF_VIP_PROOF",
                         "Kernel TCP accept() verified Player 2 source IP == 127.0.0.2 (got '" + acceptedPeerIp + "', payload='" + acceptedPayload + "')!");
                SF_CHECK(kv["VIP_BCAST_RX_OK"] == "1",
                         "UDP LAN broadcast mirror reached Player 2 listener bound on 127.0.0.2!");
                SF_CHECK(virtualIpBinds >= 3 && identitySpoofs >= 4,
                         "Shared-memory live telemetry recorded virtualIpBinds=" + std::to_string(virtualIpBinds) +
                         ", identitySpoofs=" + std::to_string(identitySpoofs));
            } else {
                closesocket(hostListen);
                hostListen = INVALID_SOCKET;
                acceptThr.join();
            }
        }
        if (exclusiveHold != INVALID_SOCKET) closesocket(exclusiveHold);
        if (hostListen != INVALID_SOCKET) closesocket(hostListen);
        WSACleanup();
    }

    // 14B. Autoperfis universais de engine (Source, Godot, CoD LAN, Unity) + templates {PLAYER_IP} / {CLIENT_PORT}
    {
        auto has_arg = [](const std::vector<std::string>& args, const std::string& needle) {
            for (const auto& a : args) {
                if (a.find(needle) != std::string::npos) return true;
            }
            return false;
        };

        sf::GameEntry srcGame{};
        srcGame.id = "src_l4d2"; srcGame.name = "Left 4 Dead 2"; srcGame.engineHint = "source";
        srcGame.executablePath = L"C:\\Games\\L4D2\\left4dead2.exe";
        const auto srcProf = sf::ProfileManager::make_default_profile_for_game(srcGame);
        SF_CHECK(srcProf.hooks.enableVirtualLoopbackIp && srcProf.hooks.enableIdentityIsolate &&
                 has_arg(srcProf.launchArgs, "+clientport") &&
                 has_arg(srcProf.launchArgs, "{CLIENT_PORT}") &&
                 has_arg(srcProf.launchArgs, "-noborder"),
                 "Source engine auto-profile enabled VirtualLoopbackIp, IdentityIsolate & +clientport {CLIENT_PORT}");

        sf::GameEntry godotGame{};
        godotGame.id = "godot_coop"; godotGame.name = "Godot Coop"; godotGame.engineHint = "godot";
        godotGame.executablePath = L"C:\\Games\\GodotCoop\\game.exe";
        const auto godotProf = sf::ProfileManager::make_default_profile_for_game(godotGame);
        SF_CHECK(!godotProf.hooks.enableVirtualLoopbackIp &&
                 has_arg(godotProf.launchArgs, "--windowed") &&
                 has_arg(godotProf.launchArgs, "--resolution") &&
                 has_arg(godotProf.launchArgs, "{WIDTH}x{HEIGHT}"),
                 "Godot engine auto-profile keeps VirtualLoopbackIp OFF (LAN-safe) & sets --windowed --resolution {WIDTH}x{HEIGHT}");

        sf::GameEntry bo2Game{};
        bo2Game.id = "bo2_lan"; bo2Game.name = "Black Ops II"; bo2Game.engineHint = "custom";
        bo2Game.executablePath = L"C:\\Games\\BO2\\t6mp.exe";
        const auto bo2Prof = sf::ProfileManager::make_default_profile_for_game(bo2Game);
        SF_CHECK(bo2Prof.hooks.enableVirtualLoopbackIp && bo2Prof.hooks.enableIdentityIsolate,
                 "Classic CoD LAN auto-profile (t6mp.exe) enabled VirtualLoopbackIp & IdentityIsolate");

        sf::GameEntry unityGame{};
        unityGame.id = "unity_steam"; unityGame.name = "Unity Steam"; unityGame.engineHint = "unity";
        unityGame.steamApiRelPath = "valheim_Data/Plugins/x86_64/steam_api64.dll"; unityGame.steamAppId = 892970u;
        unityGame.executablePath = L"C:\\Games\\Valheim\\valheim.exe";
        const auto unityProf = sf::ProfileManager::make_default_profile_for_game(unityGame);
        SF_CHECK(!unityProf.hooks.enableVirtualLoopbackIp && unityProf.hooks.enableIdentityIsolate,
                 "Standard Unity/Steam profile keeps VirtualLoopbackIp OFF (zero regression) and IdentityIsolate ON");

        // Expansão das variáveis de template {PLAYER_IP} e {CLIENT_PORT}
        sf::TemplateVars tv{};
        tv.width       = 960;
        tv.height      = 1080;
        tv.x           = 960;
        tv.y           = 0;
        tv.playerIndex = 1;  // Jogador 2 -> 127.0.0.2 e 27006
        tv.playerName  = "Player2";
        const std::string expP2 = sf::expand_template_string("+clientport {CLIENT_PORT} +ip {PLAYER_IP} -w {WIDTH} -h {HEIGHT}", tv);
        SF_CHECK(expP2 == "+clientport 27006 +ip 127.0.0.2 -w 960 -h 1080",
                 "Template vars expanded {CLIENT_PORT}=27006 and {PLAYER_IP}=127.0.0.2 cleanly");

        // Ida e volta da persistência do JSON de perfil para as flags novas
        const fs::path profPath = tempRoot / L"nucleus_prof_roundtrip.json";
        sf::GameProfile loaded{};
        SF_CHECK(sf::ProfileManager::save_profile_file(profPath, srcProf) &&
                 sf::ProfileManager::load_profile_file(profPath, loaded) &&
                 loaded.hooks.enableVirtualLoopbackIp == true &&
                 loaded.hooks.enableIdentityIsolate == true,
                 "Profile JSON round-tripped enableVirtualLoopbackIp & enableIdentityIsolate cleanly");
    }

    // 14C. Detecção do GOG Galaxy SDK (Galaxy64.dll) + persistência do Library Cache schema 6
    {
        const fs::path gogDir = tempRoot / L"GogCoopGame";
        fs::create_directories(gogDir, ec);
        write_minimal_pe_exe(gogDir / L"GogCoop.exe", true, 32768);
        { std::ofstream(gogDir / L"Galaxy64.dll") << "GOG_GALAXY_SDK"; }

        sf::GameLibrary lib;
        sf::AppSettings st;
        st.autoScanExternalGames = false;
        st.customScanFolders.push_back(gogDir);
        const fs::path cachePath = tempRoot / L"gog_schema6_cache.json";

        const auto fresh = lib.scan_all_games(st, cachePath, true);
        bool sawGogFresh = false;
        for (const auto& g : fresh) {
            if (g.name == "GogCoopGame" && g.hasGalaxySdk) sawGogFresh = true;
        }
        SF_CHECK(sawGogFresh, "Scanner detected GOG Galaxy64.dll (hasGalaxySdk=true)");

        const auto cached = lib.scan_all_games(st, cachePath, false);
        bool sawGogCached = false;
        for (const auto& g : cached) {
            if (g.name == "GogCoopGame" && g.hasGalaxySdk) sawGogCached = true;
        }
        SF_CHECK(sawGogCached, "Library cache schema 6 persisted hasGalaxySdk=true across warm loads");
    }
}

void test_low_end_optimization_and_retrobat_sync(const fs::path& tempRoot) {
    std::cout << "-- Test 15: Low-End PC Mode Settings & Native RetroBat Console Integration (es_systems_splitforge + Multi-PC Sync) --\n";

    // 15A. lowPowerMode tem padrão true e persiste ao salvar/carregar o settings.json
    {
        sf::GameLibrary lib;
        sf::AppSettings sDef{};
        SF_CHECK(sDef.lowPowerMode == true, "AppSettings::lowPowerMode defaults to true for weak PC optimization");
        sDef.lowPowerMode = false;
        const fs::path setPath = tempRoot / L"lowpower_settings.json";
        SF_CHECK(lib.save_settings(setPath, sDef), "Saved settings.json with lowPowerMode=false");
        sf::AppSettings sLoaded{};
        SF_CHECK(lib.load_settings(setPath, sLoaded) && sLoaded.lowPowerMode == false,
                 "Reloaded lowPowerMode=false cleanly from settings.json");
    }

    // 15B. Ciclo de vida multi-PC do RetroBatSync: escape de XML, cópia de arte, pulo de 32 bits, preservação de playcount, limpeza de PC obsoleto
    const fs::path mockRb = tempRoot / L"MockRetroBat";
    const fs::path esRoot = mockRb / L"emulationstation" / L".emulationstation";
    std::error_code ec;
    fs::create_directories(esRoot / L"themes" / L"es-theme-carbon" / L"art" / L"logos", ec);
    fs::create_directories(esRoot / L"themes" / L"es-theme-carbon" / L"art" / L"consoles", ec);
    fs::create_directories(esRoot / L"themes" / L"es-theme-carbon" / L"art" / L"controllers", ec);
    fs::create_directories(esRoot / L"themes" / L"es-theme-carbon" / L"art" / L"background", ec);
    fs::create_directories(esRoot / L"themes" / L"Alekfull-ARTFLIX" / L"assets" / L"arts" / L"720", ec);
    fs::create_directories(esRoot / L"themes" / L"Alekfull-ARTFLIX" / L"assets" / L"arts" / L"540", ec);
    fs::create_directories(esRoot / L"themes" / L"Alekfull-ARTFLIX" / L"assets" / L"logos", ec);
    fs::create_directories(esRoot / L"themes" / L"Alekfull-ARTFLIX" / L"assets" / L"coinops", ec);
    { std::ofstream(mockRb / L"RetroBat.exe") << "RB"; }
    { std::ofstream(mockRb / L"emulationstation" / L"emulationstation.exe") << "ES"; }
    SF_CHECK(sf::RetroBatSync::is_valid_retrobat_root(mockRb), "Recognized valid mock RetroBat root");

    const fs::path pcGamesDir = tempRoot / L"MockPcGames";
    const fs::path valExe     = pcGamesDir / L"Valheim" / L"valheim.exe";
    const fs::path dndExe     = pcGamesDir / L"DnD" / L"dnd64.exe";
    const fs::path old32Exe   = pcGamesDir / L"Old32" / L"old32.exe";
    write_minimal_pe_exe(valExe, true, 16384);
    write_minimal_pe_exe(dndExe, true, 16384);
    write_minimal_pe_exe(old32Exe, false, 16384);

    // Cache de arte do Steam simulado com payloads JPEG/PNG válidos (>64 bytes)
    const fs::path mockSteamCache = tempRoot / L"MockSteamArtCache";
    fs::create_directories(mockSteamCache, ec);
    {
        std::string fakeJpg(128, 'J'); fakeJpg[0] = '\xFF'; fakeJpg[1] = '\xD8'; fakeJpg[2] = '\xFF';
        std::ofstream(mockSteamCache / L"892970_header.jpg", std::ios::binary) << fakeJpg;
        std::string fakePng(128, 'P'); fakePng[0] = '\x89'; fakePng[1] = 'P'; fakePng[2] = 'N'; fakePng[3] = 'G';
        std::ofstream(mockSteamCache / L"892970_logo.png", std::ios::binary) << fakePng;
    }

    sf::GameEntry gVal{};
    gVal.id = "steam_892970"; gVal.name = "Valheim"; gVal.steamAppId = 892970u;
    gVal.installDir = valExe.parent_path(); gVal.executablePath = valExe;
    gVal.steamApiRelPath = "valheim_Data/Plugins/x86_64/steam_api64.dll";
    gVal.engineHint = "unity"; gVal.arch = sf::PeArch::X64;

    sf::GameEntry gDnd{};
    gDnd.id = "custom_dnd"; gDnd.name = "Dungeons & Dragons <Co-op>"; gDnd.steamAppId = 0;
    gDnd.installDir = dndExe.parent_path(); gDnd.executablePath = dndExe;
    gDnd.engineHint = "unreal"; gDnd.arch = sf::PeArch::X64;

    sf::GameEntry gOld32{};
    gOld32.id = "custom_old32"; gOld32.name = "Old 32-bit Game";
    gOld32.installDir = old32Exe.parent_path(); gOld32.executablePath = old32Exe;
    gOld32.arch = sf::PeArch::X86;

    const auto sync1 = sf::RetroBatSync::sync_games_to_drive(mockRb, {gVal, gDnd, gOld32}, {mockSteamCache}, false);
    SF_CHECK(sync1.ok && sync1.changed && sync1.gamesSynced == 2 && sync1.skipped32Bit == 1 && sync1.artCopied >= 2,
             "RetroBat sync exported 2 x64 games, skipped 1 x86 game, and copied official Steam art");

    const fs::path valEntryPath = mockRb / L"roms" / L"splitforge" / L"Valheim.splitforge";
    sf::RetroBatGameEntry parsedVal{};
    SF_CHECK(sf::RetroBatSync::load_entry_file(valEntryPath, parsedVal) &&
             parsedVal.action == "launch_game" && parsedVal.gameId == "steam_892970" &&
             parsedVal.steamAppId == 892970u && !parsedVal.retrobatRoot.empty(),
             "Loaded Valheim.splitforge JSON descriptor and auto-inferred RetroBat root cleanly");

    // Verifica se o gamelist.xml tem escape de XML válido para & e < >
    {
        std::ifstream ifs(sync1.gamelistPath, std::ios::binary);
        std::string xml((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        SF_CHECK(xml.find("Dungeons &amp; Dragons &lt;Co-op&gt;") != std::string::npos &&
                 xml.find("./media/images/app_892970.jpg") != std::string::npos &&
                 xml.find("./media/marquees/app_892970.png") != std::string::npos &&
                 xml.find("_Atualizar Jogos deste PC.splitforge") != std::string::npos,
                 "gamelist.xml escaped special XML chars and included artwork + utility entries");

        // Injeta histórico de jogo do usuário na entrada do Valheim para provar que a ressincronização o preserva!
        const size_t pos = xml.find("<path>./Valheim.splitforge</path>");
        if (pos != std::string::npos) {
            const size_t endGame = xml.find("</game>", pos);
            if (endGame != std::string::npos) {
                xml.insert(endGame, "\t\t<playcount>7</playcount>\n\t\t<gametime>4200</gametime>\n\t\t<favorite>true</favorite>\n");
                std::ofstream ofs(sync1.gamelistPath, std::ios::binary | std::ios::trunc);
                ofs << xml;
            }
        }
    }

    // Simula levar o drive do RetroBat para o PC B, onde só o Valheim está instalado (Dungeons & Dragons removido!)
    const auto syncPcB = sf::RetroBatSync::sync_games_to_drive(mockRb, {gVal}, {mockSteamCache}, false);
    SF_CHECK(syncPcB.ok && syncPcB.changed && syncPcB.gamesSynced == 1 && syncPcB.staleRemoved == 1,
             "Moving RetroBat drive to PC B automatically pruned 1 stale .splitforge entry from PC A");
    {
        std::ifstream ifs(syncPcB.gamelistPath, std::ios::binary);
        std::string xml((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        SF_CHECK(xml.find("<playcount>7</playcount>") != std::string::npos &&
                 xml.find("<gametime>4200</gametime>") != std::string::npos &&
                 xml.find("<favorite>true</favorite>") != std::string::npos,
                 "Re-syncing gamelist.xml preserved user playcount, gametime, and favorite metadata");
    }

    // Ressincronização idempotente resulta em changed == false (zero gravações redundantes em disco!)
    const auto syncIdem = sf::RetroBatSync::sync_games_to_drive(mockRb, {gVal}, {mockSteamCache}, false);
    SF_CHECK(syncIdem.ok && !syncIdem.changed, "Repeated identical sync reported changed=false (idempotent)");

    // 15C. install_integration() completo + prova ao vivo do SplitForge.exe --retrobat-sync sem interface
    const fs::path binDir = get_exe_dir();
    sf::AppSettings emptyScanSet;
    emptyScanSet.autoScanExternalGames = false;
    const auto instRep = sf::RetroBatSync::install_integration(mockRb, binDir, emptyScanSet, false);
    SF_CHECK(instRep.ok && instRep.copiedRuntime && instRep.wroteSystemCfg &&
             instRep.wroteStartupScripts && instRep.installedCarbonArt && instRep.installedArtflixArt,
             "RetroBatSync::install_integration deployed runtime, es_systems_splitforge.cfg, scripts & Carbon+ARTFLIX art");
    SF_CHECK(fs::is_regular_file(esRoot / L"es_systems_splitforge.cfg", ec) &&
             fs::is_regular_file(esRoot / L"scripts" / L"start" / L"sync_splitforge.bat", ec) &&
             fs::is_regular_file(esRoot / L"scripts" / L"update-gamelists" / L"sync_splitforge.bat", ec) &&
             fs::is_regular_file(esRoot / L"themes" / L"es-theme-carbon" / L"art" / L"logos" / L"splitforge.png", ec) &&
             !fs::exists(esRoot / L"themes" / L"es-theme-carbon" / L"art" / L"logos" / L"splitforge.svg", ec) &&
             fs::is_regular_file(esRoot / L"themes" / L"Alekfull-ARTFLIX" / L"splitforge" / L"custom.xml", ec),
             "Verified RetroBat drop-in config, startup hooks, and pure PNG wordmark (broken NanoSVG removed)");

    // Teste ao vivo da CLI sem interface: SplitForge.exe --retrobat-sync <mockRbHeadless>
    const fs::path mockRbHeadless = tempRoot / L"MockRetroBatHeadless";
    fs::create_directories(mockRbHeadless / L"roms", ec);
    const fs::path sfExe = binDir / L"SplitForge.exe";
    const std::wstring cliCmd = L"\"" + sfExe.wstring() + L"\" --retrobat-sync \"" + mockRbHeadless.wstring() + L"\"";
    std::vector<wchar_t> cmdBuf(cliCmd.begin(), cliCmd.end());
    cmdBuf.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const bool launchedCli = CreateProcessW(sfExe.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE,
                                            CREATE_NO_WINDOW, nullptr, binDir.c_str(), &si, &pi) != FALSE;
    DWORD cliExit = 999;
    if (launchedCli) {
        const DWORD wr = WaitForSingleObject(pi.hProcess, 15000);
        if (wr == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &cliExit);
        else TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    SF_CHECK(launchedCli && cliExit == 0 &&
             fs::is_regular_file(mockRbHeadless / L"roms" / L"splitforge" / L"gamelist.xml", ec) &&
             fs::is_regular_file(mockRbHeadless / L"roms" / L"splitforge" / L".last_pc_sync.json", ec),
             "Live SplitForge.exe --retrobat-sync ran 100% headless with exit code 0 and generated gamelist.xml!");
}

void test_six_player_and_multi_monitor_suite(const fs::path& tempRoot) {
    std::cout << "-- Test 16: 6-Player/Monitor Layouts, Multi-Monitor Mixes & Live P6 Hook Proof --\n";

    std::vector<sf::MonitorInfo> mons;
    sf::MonitorInfo m0;
    m0.index     = 0;
    m0.fullRect  = {0, 0, 2560, 1440};
    m0.workRect  = {0, 0, 2560, 1400};
    m0.isPrimary = true;
    mons.push_back(m0);

    sf::MonitorInfo m1;
    m1.index    = 1;
    m1.fullRect = {2560, 0, 1920, 1080};
    m1.workRect = {2560, 0, 1920, 1040};
    mons.push_back(m1);

    auto rects_overlap = [](const sf::SharedRect& a, const sf::SharedRect& b) {
        return a.x < (b.x + b.width) && (a.x + a.width) > b.x &&
               a.y < (b.y + b.height) && (a.y + a.height) > b.y;
    };

    auto verify_monitor_partition = [&](const std::vector<sf::SharedRect>& rects,
                                        const sf::SharedRect& bounds,
                                        bool expectExactCoverage,
                                        const std::string& label) {
        bool allInside = !rects.empty();
        bool noOverlap = true;
        int64_t areaSum = 0;
        for (size_t i = 0; i < rects.size(); ++i) {
            const auto& r = rects[i];
            if (r.width < 160 || r.height < 120 ||
                r.x < bounds.x || r.y < bounds.y ||
                r.x + r.width > bounds.x + bounds.width ||
                r.y + r.height > bounds.y + bounds.height) {
                allInside = false;
            }
            areaSum += static_cast<int64_t>(r.width) * static_cast<int64_t>(r.height);
            for (size_t j = i + 1; j < rects.size(); ++j) {
                if (rects_overlap(r, rects[j])) noOverlap = false;
            }
        }
        const int64_t totalArea = static_cast<int64_t>(bounds.width) * static_cast<int64_t>(bounds.height);
        const bool areaOk = !expectExactCoverage || (areaSum == totalArea);
        SF_CHECK(allInside && noOverlap && areaOk,
                 label + " (inside=" + (allInside ? "1" : "0") + ", noOverlap=" + (noOverlap ? "1" : "0") +
                     ", areaExact=" + (areaOk ? "1" : "0") + ")");
    };

    // 16A. Checagem exaustiva de TODOS os layouts de monitor único de 1P a 6P (zero sobreposição, 100% de cobertura de pixels!)
    for (int count = 1; count <= sf::kMaxPlayersPerMonitor; ++count) {
        const auto valid = sf::valid_monitor_layouts_for_count(count);
        SF_CHECK(!valid.empty(), "Valid layout list non-empty for " + std::to_string(count) + "P");
        for (sf::MonitorSplitLayout lay : valid) {
            const auto raw1080 = sf::compute_single_monitor_rects(m1.fullRect, count, lay, 0, sf::AspectFitMode::FillSlot);
            SF_CHECK(static_cast<int>(raw1080.size()) == count,
                     std::to_string(count) + "P " + sf::monitor_split_layout_name(lay, count) + " returns exact slot count");
            verify_monitor_partition(raw1080, m1.fullRect, true,
                                     std::string("1080p ") + std::to_string(count) + "P " + sf::monitor_split_layout_name(lay, count));

            const auto fit16x9 = sf::compute_single_monitor_rects(m0.fullRect, count, lay, 0, sf::AspectFitMode::Fit16x9);
            verify_monitor_partition(fit16x9, m0.fullRect, false,
                                     std::string("1440p 16:9-fit ") + std::to_string(count) + "P " + sf::monitor_split_layout_name(lay, count));
        }
    }

    // Verifica as coordenadas exatas da grade 6P em 1920x1080 (3x2 = 640x540, 2x3 = 960x360)
    const auto g6_3x2 = sf::compute_single_monitor_rects(m1.fullRect, 6, sf::MonitorSplitLayout::SixGrid3x2, 0, sf::AspectFitMode::FillSlot);
    SF_CHECK(g6_3x2.size() == 6 &&
             g6_3x2[0].x == 2560 && g6_3x2[0].y == 0   && g6_3x2[0].width == 640 && g6_3x2[0].height == 540 &&
             g6_3x2[5].x == 3840 && g6_3x2[5].y == 540 && g6_3x2[5].width == 640 && g6_3x2[5].height == 540,
             "6P Grid 3x2 on 1920x1080 produces six exact 640x540 cells");

    const auto g6_2x3 = sf::compute_single_monitor_rects(m1.fullRect, 6, sf::MonitorSplitLayout::SixGrid2x3, 0, sf::AspectFitMode::FillSlot);
    SF_CHECK(g6_2x3.size() == 6 &&
             g6_2x3[0].width == 960 && g6_2x3[0].height == 360 &&
             g6_2x3[5].x == 3520 && g6_2x3[5].y == 720 && g6_2x3[5].width == 960 && g6_2x3[5].height == 360,
             "6P Grid 2x3 on 1920x1080 produces six exact 960x360 cells");

    // 16B. Combinações heterogêneas de vários monitores: 1+1, 1+2, 2+2 (layouts independentes!), 2+4, 3+3 e 6+6=12P!
    {
        // 1+1
        const auto r11 = sf::compute_multi_monitor_layout({0, 1}, {sf::MonitorSplitLayout::Auto, sf::MonitorSplitLayout::Auto}, mons);
        SF_CHECK(r11.size() == 2 &&
                 r11[0].x == 0 && r11[0].width == 2560 && r11[0].height == 1440 &&
                 r11[1].x == 2560 && r11[1].width == 1920 && r11[1].height == 1080,
                 "Multi-Monitor 1+1 gives P1 full Mon1 (2560x1440) and P2 full Mon2 (1920x1080)");

        // 1+2 (P1 com o Mon1 inteiro, P2+P3 divididos na vertical no Mon2!)
        const auto r12 = sf::compute_multi_monitor_layout(
            {0, 1, 1}, {sf::MonitorSplitLayout::Auto, sf::MonitorSplitLayout::Vertical}, mons);
        SF_CHECK(r12.size() == 3 &&
                 r12[0].x == 0 && r12[0].width == 2560 && r12[0].height == 1440 &&
                 r12[1].x == 2560 && r12[1].y == 0   && r12[1].width == 1920 && r12[1].height == 540 &&
                 r12[2].x == 2560 && r12[2].y == 540 && r12[2].width == 1920 && r12[2].height == 540,
                 "Multi-Monitor 1+2 gives P1 full Mon1 and P2+P3 Top/Bottom on Mon2");

        // 2+2 com layouts INDEPENDENTES (Mon1 horizontal lado a lado, Mon2 vertical em cima/embaixo)
        const auto r22 = sf::compute_multi_monitor_layout(
            {0, 0, 1, 1}, {sf::MonitorSplitLayout::Horizontal, sf::MonitorSplitLayout::Vertical}, mons);
        SF_CHECK(r22.size() == 4 &&
                 r22[0].x == 0    && r22[0].width == 1280 && r22[0].height == 1440 &&
                 r22[1].x == 1280 && r22[1].width == 1280 && r22[1].height == 1440 &&
                 r22[2].x == 2560 && r22[2].y == 0   && r22[2].width == 1920 && r22[2].height == 540 &&
                 r22[3].x == 2560 && r22[3].y == 540 && r22[3].width == 1920 && r22[3].height == 540,
                 "Multi-Monitor 2+2 applies Horizontal on Mon1 and Vertical independently on Mon2");

        // 6+6 = 12P, teste de estresse máximo com dois monitores (Mon1 3x2 + Mon2 2x3)
        const std::vector<int> assign12 = {0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1};
        const auto r12p = sf::compute_multi_monitor_layout(
            assign12, {sf::MonitorSplitLayout::SixGrid3x2, sf::MonitorSplitLayout::SixGrid2x3}, mons);
        SF_CHECK(r12p.size() == 12, "Multi-Monitor 6+6 produces 12 distinct rectangles");
        std::vector<sf::SharedRect> mon0Rects(r12p.begin(), r12p.begin() + 6);
        std::vector<sf::SharedRect> mon1Rects(r12p.begin() + 6, r12p.end());
        verify_monitor_partition(mon0Rects, m0.fullRect, true, "Dual-Monitor 6+6 Mon1 (SixGrid3x2)");
        verify_monitor_partition(mon1Rects, m1.fullRect, true, "Dual-Monitor 6+6 Mon2 (SixGrid2x3)");
    }

    // 16C. Preflight + helpers de slot só HID do IPC v11 (P5..P12)
    SF_CHECK(sf::is_gamepad_input_slot(0) && sf::is_gamepad_input_slot(3) &&
             sf::is_gamepad_input_slot(sf::kInputSlotHidOnly) && !sf::is_gamepad_input_slot(sf::kInputSlotKbm),
             "is_gamepad_input_slot distinguishes XInput 0..3 & HID-only (-2) from KBM (-1)");
    SF_CHECK(sf::remap_xinput_user_index(0, sf::kInputSlotHidOnly) == -1 &&
             sf::remap_xinput_user_index(1, sf::kInputSlotHidOnly) == -1,
             "HID-only slot (-2) hides XInput 0..3 so P1..P4 XInput controllers never leak into P5..P12");
    {
        sf::GameEntry fakeGame;
        fakeGame.id             = "test6p";
        fakeGame.name           = "Test 6P Game";
        fakeGame.executablePath = get_exe_dir() / L"splitforge_dummy_target.exe";
        sf::GameProfile prof;
        prof.steamEmu.enabled = false;
        prof.checkFirewall    = false;
        sf::AppSettings set;
        const fs::path hookDll = get_exe_dir() / L"splitforge_hook64.dll";

        const auto rep6  = sf::PreflightChecker::run_checks(fakeGame, prof, set, hookDll, 6, false);
        const auto rep12 = sf::PreflightChecker::run_checks(fakeGame, prof, set, hookDll, 12, false);
        const auto rep13 = sf::PreflightChecker::run_checks(fakeGame, prof, set, hookDll, 13, false);
        SF_CHECK(!rep6.hasBlockers(),  "Preflight allows 6 players cleanly with zero blockers");
        SF_CHECK(!rep12.hasBlockers(), "Preflight allows 12 players (6+6 multi-monitor) cleanly");
        SF_CHECK(rep13.hasBlockers(),  "Preflight rejects > 12 players with blocker");
    }

    // 16D. PROVA DE INJEÇÃO DE DLL AO VIVO PARA O JOGADOR 6 (slot só HID -2, IP virtual 127.0.0.6, Virtual Display do Mon 2, SplitForge-P6!)
    const fs::path binDir   = get_exe_dir();
    const fs::path hookDll  = binDir / L"splitforge_hook64.dll";
    const fs::path dummyExe = binDir / L"splitforge_dummy_target.exe";
    const fs::path p6Dir    = tempRoot / L"live_p6_proof";
    std::error_code ec;
    fs::create_directories(p6Dir, ec);
    const fs::path outFile = p6Dir / L"p6_result.txt";

    // Sobe um acceptor TCP local em loopback para provar que o P6 faz bind com IP de origem 127.0.0.6!
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in srvAddr{};
    srvAddr.sin_family      = AF_INET;
    srvAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    srvAddr.sin_port        = 0;
    uint16_t srvPort = 0;
    if (srv != INVALID_SOCKET && bind(srv, reinterpret_cast<sockaddr*>(&srvAddr), sizeof(srvAddr)) == 0 && listen(srv, 2) == 0) {
        int alen = sizeof(srvAddr);
        if (getsockname(srv, reinterpret_cast<sockaddr*>(&srvAddr), &alen) == 0) {
            srvPort = ntohs(srvAddr.sin_port);
        }
    }
    std::string observedPeerIp;
    std::thread acceptThread([srv, &observedPeerIp]() {
        if (srv == INVALID_SOCKET) return;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(srv, &rfds);
        timeval tv{8, 0};
        if (select(0, &rfds, nullptr, nullptr, &tv) > 0) {
            sockaddr_in peer{};
            int plen = sizeof(peer);
            SOCKET c = accept(srv, reinterpret_cast<sockaddr*>(&peer), &plen);
            if (c != INVALID_SOCKET) {
                char ipStr[64]{};
                inet_ntop(AF_INET, &peer.sin_addr, ipStr, sizeof(ipStr));
                observedPeerIp = ipStr;
                closesocket(c);
            }
        }
        closesocket(srv);
    });

    const uint16_t p6SharedPort = 47966;
    const std::wstring cmdLine = L"\"" + dummyExe.wstring() + L"\" --identity-vip-proof \"" +
                                 outFile.wstring() + L"\" " + std::to_wstring(srvPort) +
                                 L" " + std::to_wstring(p6SharedPort);
    std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
    cmdBuf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const bool created = CreateProcessW(dummyExe.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE,
                                        CREATE_SUSPENDED, nullptr, p6Dir.c_str(), &si, &pi) != FALSE;
    SF_CHECK(created, "Created suspended P6 dummy target process for live IPC v11 hook proof");
    if (created) {
        const std::wstring shmName = sf::make_shared_mem_name(pi.dwProcessId);
        HANDLE hShm = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(sf::HookConfig), shmName.c_str());
        auto* cfg = hShm ? reinterpret_cast<sf::HookConfig*>(MapViewOfFile(hShm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(sf::HookConfig))) : nullptr;
        SF_CHECK(cfg != nullptr, "Mapped IPC v11 HookConfig shared memory for P6");
        if (cfg) {
            std::memset(static_cast<void*>(cfg), 0, sizeof(sf::HookConfig));
            cfg->magic                = sf::kIpcMagic;
            cfg->version              = sf::kIpcVersion;
            cfg->structSize           = sizeof(sf::HookConfig);
            cfg->flags                = sf::HookFlag_XInputIsolation | sf::HookFlag_RawInputFilter |
                                        sf::HookFlag_DirectInputFilter | sf::HookFlag_VirtualDisplay |
                                        sf::HookFlag_LanSocketBridge | sf::HookFlag_VirtualLoopbackIp |
                                        sf::HookFlag_IdentityIsolate;
            cfg->hostPid              = GetCurrentProcessId();
            cfg->targetPid            = pi.dwProcessId;
            cfg->playerIndex          = 5;  // Jogador 6 (base 0!)
            cfg->playerCount          = 6;
            cfg->assignedXInputSlot   = sf::kInputSlotHidOnly;  // -2: slot só HID/DirectInput para o P6!
            cfg->virtualLoopbackIpNet = htonl(0x7F000006u);     // 127.0.0.6
            sf::write_live_target_rect(cfg, {3840, 540, 640, 540});  // Célula 6P inferior direita do Monitor 2
            sf::safe_wcscpy(cfg->logDir,        sf::kMaxPathBuf, p6Dir.wstring());
            sf::safe_wcscpy(cfg->instanceName,  64, L"Player6");
            sf::safe_wcscpy(cfg->gameProfileId, 64, L"test6p");

            std::string injErr;
            const bool injOk = sf::inject_hook_dll_suspended(pi.hProcess, pi.dwProcessId, hookDll, cfg, &injErr);
            SF_CHECK(injOk && cfg->hookInitDone == 1, "Injected IPC v11 splitforge_hook64.dll into P6: " + injErr);

            ResumeThread(pi.hThread);
            const DWORD wr = WaitForSingleObject(pi.hProcess, 10000);
            SF_CHECK(wr == WAIT_OBJECT_0, "P6 hooked process exited cleanly");
            if (wr != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);

            UnmapViewOfFile(cfg);
        }
        if (hShm) CloseHandle(hShm);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    if (acceptThread.joinable()) acceptThread.join();

    {
        std::map<std::string, std::string> kv;
        std::ifstream ifs(outFile);
        std::string line;
        while (std::getline(ifs, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const auto eq = line.find('=');
            if (eq != std::string::npos) kv[line.substr(0, eq)] = line.substr(eq + 1);
        }
        SF_CHECK(kv["USER_W"] == "Player6",        "P6 GetUserNameW isolated as Player6 (got '" + kv["USER_W"] + "')");
        SF_CHECK(kv["PC_W"] == "SplitForge-P6",    "P6 GetComputerNameW isolated as SplitForge-P6 (got '" + kv["PC_W"] + "')");
        SF_CHECK(kv["BOUND_IP"] == "127.0.0.6",    "P6 ForceBindIP bound 127.0.0.6 (got '" + kv["BOUND_IP"] + "')");
        SF_CHECK(kv["VIP_BCAST_RX_OK"] == "1",     "UDP LAN broadcast mirror reached P6 listener on 127.0.0.6!");
        SF_CHECK(observedPeerIp == "127.0.0.6",    "Live TCP kernel accept() observed P6 virtual source IP 127.0.0.6 (got '" + observedPeerIp + "')");
    }

    // 16E. Verifica se a config do RetroBat anuncia os cores 5p_auto e 6p_auto
    const fs::path rbTest = tempRoot / L"MockRetroBat6P";
    fs::create_directories(rbTest / L"emulationstation" / L".emulationstation", ec);
    sf::AppSettings rbSet;
    rbSet.autoScanExternalGames = false;
    const auto rbInst = sf::RetroBatSync::install_integration(rbTest, binDir, rbSet, false);
    std::string rbCfgXml;
    {
        std::ifstream ifs(rbTest / L"emulationstation" / L".emulationstation" / L"es_systems_splitforge.cfg");
        rbCfgXml.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    }
    SF_CHECK(rbInst.ok &&
             rbCfgXml.find("<core>5p_auto</core>") != std::string::npos &&
             rbCfgXml.find("<core>6p_auto</core>") != std::string::npos,
             "RetroBat es_systems_splitforge.cfg includes 5p_auto and 6p_auto cores");
}

void test_cross_game_hardening_suite(const fs::path& tempRoot) {
    std::cout << "-- Test 17: Cross-Game Hardening Suite (OS Caller Guard, Steam Junctions, Mutable Copy, UDP Excl, HID Alt Prefix, P6 KBM) --\n";

    std::error_code ec;

    // 17A. WorkspaceBuilder numa árvore estilo Unreal de jogo Steam LAN:
    //   - HeavyAssets/ DEVE continuar como junction NTFS instantânea mesmo com steamEmu.enabled == true (excludeNames não vazio)!
    //   - Game/Binaries/Win64 e Engine/Binaries/ThirdParty/Steamworks/Win64 DEVEM ser diretórios reais (não junctions)!
    //   - Configs pequenas e mutáveis (settings.ini, user.cfg) DEVEM ser copiadas para o P1 nunca alterar a pasta original da instalação!
    {
        const fs::path mockUeDir  = tempRoot / L"MockUnrealSteam";
        const fs::path heavyDir   = mockUeDir / L"HeavyAssets";
        const fs::path exeDir     = mockUeDir / L"Game" / L"Binaries" / L"Win64";
        const fs::path apiDir     = mockUeDir / L"Engine" / L"Binaries" / L"ThirdParty" / L"Steamworks" / L"Win64";
        fs::create_directories(heavyDir, ec);
        fs::create_directories(exeDir, ec);
        fs::create_directories(apiDir, ec);

        const fs::path gameExe   = exeDir / L"Game-Win64-Shipping.exe";
        const fs::path apiDll    = apiDir / L"steam_api64.dll";
        const fs::path rootIni   = mockUeDir / L"settings.ini";
        const fs::path exeCfg    = exeDir / L"user.cfg";
        const fs::path origAppId = mockUeDir / L"steam_appid.txt";
        { std::ofstream(heavyDir / L"chunk0.pak") << "BIG_PAK_DATA"; }
        { std::ofstream(gameExe) << "UE_EXE"; }
        { std::ofstream(apiDll) << "STEAM_API_ORIG"; }
        { std::ofstream(rootIni) << "HostSetting=ORIG\n"; }
        { std::ofstream(exeCfg) << "Fov=90\n"; }
        { std::ofstream(origAppId) << "999999\n"; }

        sf::GameProfile ueProf;
        ueProf.id                       = "mock_ue_steam";
        ueProf.steamAppId               = 123456;
        ueProf.steamEmu.enabled         = true;
        ueProf.steamEmu.mode            = "coldclient";
        ueProf.steamEmu.steamApiRelPath = "Engine/Binaries/ThirdParty/Steamworks/Win64/steam_api64.dll";

        sf::InstanceWorkspace ws;
        std::string err;
        const fs::path wsRoot = tempRoot / L"HardenInstances";
        SF_CHECK(sf::WorkspaceBuilder::build_instance_workspace(mockUeDir, gameExe, ueProf, wsRoot, 0, ws, &err),
                 "WorkspaceBuilder built Steam LAN Unreal workspace cleanly: " + err);
        SF_CHECK(ws.junctionsCreated >= 1,
                 "HeavyAssets stayed an instant NTFS Junction even with Steam LAN excludeNames active");
        const DWORD heavyAttr = GetFileAttributesW((ws.gameLinkDir / L"HeavyAssets").c_str());
        SF_CHECK(heavyAttr != INVALID_FILE_ATTRIBUTES && (heavyAttr & FILE_ATTRIBUTE_REPARSE_POINT) != 0,
                 "HeavyAssets is a real NTFS reparse-point junction (zero multi-GB asset copying!)");

        const DWORD exeDirAttr = GetFileAttributesW(ws.executablePath.parent_path().c_str());
        const DWORD apiDirAttr = GetFileAttributesW((ws.gameLinkDir / L"Engine" / L"Binaries" / L"ThirdParty" / L"Steamworks" / L"Win64").c_str());
        SF_CHECK(exeDirAttr != INVALID_FILE_ATTRIBUTES && (exeDirAttr & FILE_ATTRIBUTE_REPARSE_POINT) == 0,
                 "Unreal Binaries/Win64 exe directory is a REAL dir (safe for isolated steam_appid.txt)");
        SF_CHECK(apiDirAttr != INVALID_FILE_ATTRIBUTES && (apiDirAttr & FILE_ATTRIBUTE_REPARSE_POINT) == 0,
                 "Unreal Steamworks steam_api64.dll directory is a REAL dir (never writes into real game install)");
        SF_CHECK(!fs::exists(ws.gameLinkDir / L"steam_appid.txt", ec),
                 "Original root steam_appid.txt cleanly excluded for ColdClient");

        // Alterar settings.ini e user.cfg copiados dentro do workspace do P1 NÃO DEVE alterar os arquivos originais
        { std::ofstream(ws.gameLinkDir / L"settings.ini", std::ios::trunc) << "HostSetting=P1_MUTATED\n"; }
        { std::ofstream(ws.executablePath.parent_path() / L"user.cfg", std::ios::trunc) << "Fov=110\n"; }
        std::string origIniTxt, origCfgTxt;
        { std::ifstream ifs(rootIni); std::getline(ifs, origIniTxt); }
        { std::ifstream ifs(exeCfg);  std::getline(ifs, origCfgTxt); }
        SF_CHECK(origIniTxt == "HostSetting=ORIG", "Auto-copied settings.ini protected original game folder from mutation");
        SF_CHECK(origCfgTxt == "Fov=90", "Auto-copied exe-dir user.cfg protected original game folder from mutation");
        SF_CHECK(sf::WorkspaceBuilder::cleanup_workspace(ws, false, &err), "Cleaned up Unreal workspace safely");
        SF_CHECK(fs::exists(heavyDir / L"chunk0.pak", ec), "Original HeavyAssets/chunk0.pak untouched after cleanup");
    }

    // 17B. Autoperfil do Godot NÃO DEVE forçar VirtualLoopbackIp (127.0.0.1 quebra ENet/WebSocket em LAN/Internet!)
    {
        sf::GameEntry godotGame;
        godotGame.id             = "mock_godot";
        godotGame.name           = "Mock Godot";
        godotGame.executablePath = L"C:\\Games\\MockGodot\\MockGodot.exe";
        godotGame.engineHint     = "godot";
        const sf::GameProfile gp = sf::ProfileManager::make_default_profile_for_game(godotGame);
        SF_CHECK(!gp.hooks.enableVirtualLoopbackIp,
                 "Godot default profile disables VirtualLoopbackIp so LAN/Internet multiplayer stays intact");
    }

    // 17C. Prova ao vivo do reforço injetado (allowlist de sync do SO, portas UDP exclusivas, prefixos HID alternativos, CDS ANSI, bloqueio de teclado/mouse do P6)
    const fs::path binDir   = get_exe_dir();
    const fs::path hookDll  = binDir / L"splitforge_hook64.dll";
    const fs::path dummyExe = binDir / L"splitforge_dummy_target.exe";
    const fs::path hDir     = tempRoot / L"HardenLive";
    fs::create_directories(hDir, ec);
    const fs::path outFile  = hDir / L"harden_result.txt";

    HANDLE hHostSvc  = CreateEventW(nullptr, FALSE, FALSE, L"Local\\SvcctrlStartEvent_TestSF");
    HANDLE hHostDx   = CreateSemaphoreW(nullptr, 1, 1, L"Local\\DXEnableCapture_TestSF");
    HANDLE hHostFmod = CreateEventW(nullptr, FALSE, FALSE, L"Local\\FMOD_TestSF");
    HANDLE hHostGame = CreateMutexW(nullptr, FALSE, L"SplitForgeHardenGameMutex");

    std::wstring cmd = L"\"" + dummyExe.wstring() + L"\" --hardening-proof \"" + outFile.wstring() + L"\"";
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const BOOL launched = CreateProcessW(
        dummyExe.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE,
        CREATE_SUSPENDED, nullptr, binDir.c_str(), &si, &pi);
    SF_CHECK(launched != FALSE, "Launched live hardening dummy target CREATE_SUSPENDED");

    if (launched) {
        const std::wstring shmName = sf::make_shared_mem_name(pi.dwProcessId);
        HANDLE hShm = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(sf::HookConfig), shmName.c_str());
        auto* cfg = hShm ? reinterpret_cast<sf::HookConfig*>(MapViewOfFile(hShm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(sf::HookConfig))) : nullptr;
        if (cfg) {
            std::memset(static_cast<void*>(cfg), 0, sizeof(sf::HookConfig));
            cfg->magic              = sf::kIpcMagic;
            cfg->version            = sf::kIpcVersion;
            cfg->structSize         = sizeof(sf::HookConfig);
            cfg->flags              = sf::HookFlag_MutexIsolate | sf::HookFlag_LanSocketBridge |
                                      sf::HookFlag_RawInputFilter | sf::HookFlag_WindowClamp |
                                      sf::HookFlag_FakeFocus | sf::HookFlag_BlockKbmInput |
                                      sf::HookFlag_IdentityIsolate | sf::HookFlag_PhotonRedirect;
            std::strncpy(cfg->photonTargetIp, "127.0.0.1", sizeof(cfg->photonTargetIp) - 1);
            cfg->hostPid            = GetCurrentProcessId();
            cfg->targetPid          = pi.dwProcessId;
            cfg->playerIndex        = 5;  // Jogador 6
            cfg->playerCount        = 6;
            cfg->assignedXInputSlot = sf::kInputSlotHidOnly;  // -2: slot só HID para P5..P12!
            cfg->steamListenPort    = 47584;
            cfg->blockedHidCount    = 1;
            sf::safe_wcscpy(cfg->blockedHidPaths[0], sf::kMaxHidPathBuf,
                            L"\\\\?\\hid#vid_dead&pid_beef#sf_harden_test#{4d1e55b2-f16f-11cf-88cb-001111000030}");
            sf::write_live_target_rect(cfg, {0, 0, 640, 480});
            sf::safe_wcscpy(cfg->logDir,        sf::kMaxPathBuf, hDir.wstring());
            sf::safe_wcscpy(cfg->instanceName,  64, L"Player6");
            sf::safe_wcscpy(cfg->gameProfileId, 64, L"harden_test");

            std::string injErr;
            const bool injOk = sf::inject_hook_dll_suspended(pi.hProcess, pi.dwProcessId, hookDll, cfg, &injErr);
            SF_CHECK(injOk && cfg->hookInitDone == 1, "Injected splitforge_hook64.dll into hardening proof: " + injErr);

            ResumeThread(pi.hThread);
            const DWORD wr = WaitForSingleObject(pi.hProcess, 10000);
            SF_CHECK(wr == WAIT_OBJECT_0, "Hardening proof target exited cleanly");
            if (wr != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
            UnmapViewOfFile(cfg);
        }
        if (hShm) CloseHandle(hShm);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }

    if (hHostSvc)  CloseHandle(hHostSvc);
    if (hHostDx)   CloseHandle(hHostDx);
    if (hHostFmod) CloseHandle(hHostFmod);
    if (hHostGame) CloseHandle(hHostGame);

    {
        std::map<std::string, std::string> kv;
        std::ifstream ifs(outFile);
        std::string line;
        while (std::getline(ifs, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const auto eq = line.find('=');
            if (eq != std::string::npos) kv[line.substr(0, eq)] = line.substr(eq + 1);
        }
        SF_CHECK(kv["SYNC_OS_ALLOWLIST_OK"] == "1", "OS/GPU/FMOD/PID-scoped sync names NEVER renamed by MutexIsolate");
        SF_CHECK(kv["SYNC_GAME_ISO_OK"] == "1",     "Game single-instance mutex STILL isolated cleanly");
        SF_CHECK(kv["UDP_EXCL_PORTS_OK"] == "1",    "Steam/Unreal/Source/Valheim/unicast UDP ports preserve WSAEADDRINUSE");
        SF_CHECK(kv["UDP_LAN_SHARED_OK"] == "1",    "Generic wildcard LAN discovery UDP port STILL shares cleanly");
        SF_CHECK(kv["HID_ALT_PREFIX_OK"] == "1",    "Alternate HID prefixes (\\\\.\\, \\??\\, alt GUID) ALL blocked");
        SF_CHECK(kv["CDS_ANSI_OK"] == "1",          "ANSI ChangeDisplaySettingsA(CDS_FULLSCREEN) blocked cleanly");
        SF_CHECK(kv["P6_KBM_BLOCKED_OK"] == "1",    "P5..P12 HID-only slot (-2) cleanly blocks keyboard WM_KEYDOWN");
        SF_CHECK(kv["IDENTITY_GAME_OK"] == "1",     "Game-originated GetComputerNameExW still spoofed to SplitForge-P6");
        SF_CHECK(kv["KBM_POLL_BLOCKED_OK"] == "1",  "GetAsyncKeyState / GetKeyState / GetKeyboardState blocked for gamepad slot");
        SF_CHECK(kv["PHOTON_EX_DNS_OK"] == "1",     "GetAddrInfoExW with AI_NUMERICHOST redirects ns.photonengine.io -> 127.0.0.1");
    }
}

void test_stress_fuzz_and_edge_cases_suite(const fs::path& tempRoot) {
    std::cout << "-- Test 18: Stress, Fuzzing & Edge-Case Torture Suite (BOM/UTF-16, Photon Fuzz+6P+TCP Frag, DirectNet 4xTCP, Layout Bounds, RetroBat UTF-8) --\n";

    std::error_code ec;
    const fs::path stDir = tempRoot / L"StressSuite";
    fs::create_directories(stDir, ec);

    // 18A. Resiliência de encoding do ConfigPatcher: JSON UTF-8 com BOM, JSON de 0 byte, INI UTF-8 com BOM, INI Unreal UTF-16 LE
    {
        sf::TemplateVars tv;
        tv.width = 960; tv.height = 1080; tv.playerIndex = 1; tv.playerName = "Player2";

        // JSON UTF-8 com BOM (padrão Encoding.UTF8 do C# no Unity!)
        const fs::path bomJson = stDir / L"bom_settings.json";
        {
            std::ofstream ofs(bomJson, std::ios::binary);
            const unsigned char bom[3] = {0xEF, 0xBB, 0xBF};
            ofs.write(reinterpret_cast<const char*>(bom), 3);
            ofs << R"({"keep":"ok","video":{"w":1920}})";
        }
        sf::PatchOperation jop;
        jop.path = "video.w"; jop.value = "{WIDTH}";
        std::string err;
        SF_CHECK(sf::ConfigPatcher::patch_json_file(bomJson, {jop}, tv, &err),
                 "Patched UTF-8 BOM JSON cleanly without parse_error: " + err);
        {
            std::ifstream ifs(bomJson, std::ios::binary);
            auto parsed = nlohmann::json::parse(ifs);
            SF_CHECK(parsed["keep"] == "ok" && parsed["video"]["w"] == "960",
                     "UTF-8 BOM JSON preserved untouched key & updated target value");
        }

        // Arquivo JSON vazio de 0 byte
        const fs::path emptyJson = stDir / L"empty.json";
        { std::ofstream ofs(emptyJson, std::ios::binary); }
        SF_CHECK(sf::ConfigPatcher::patch_json_file(emptyJson, {jop}, tv, &err),
                 "Patched empty 0-byte JSON file cleanly as new object");

        // INI UTF-8 com BOM em que a linha 0 é [Display]
        const fs::path bomIni = stDir / L"bom.ini";
        {
            std::ofstream ofs(bomIni, std::ios::binary);
            const unsigned char bom[3] = {0xEF, 0xBB, 0xBF};
            ofs.write(reinterpret_cast<const char*>(bom), 3);
            ofs << "[Display]\r\nWidth=1920\r\nFullscreen=1\r\n";
        }
        sf::PatchOperation iop;
        iop.section = "Display"; iop.key = "Width"; iop.iniValue = "{WIDTH}";
        SF_CHECK(sf::ConfigPatcher::patch_ini_file(bomIni, {iop}, tv, &err),
                 "Patched UTF-8 BOM INI cleanly: " + err);
        {
            std::ifstream ifs(bomIni, std::ios::binary);
            std::string body((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            const size_t firstSec = body.find("[Display]");
            const size_t secondSec = (firstSec == std::string::npos) ? std::string::npos : body.find("[Display]", firstSec + 1);
            SF_CHECK(firstSec != std::string::npos && secondSec == std::string::npos && body.find("Width=960") != std::string::npos,
                     "UTF-8 BOM INI matched line-0 [Display] in-place with ZERO duplicate section");
        }

        // GameUserSettings.ini do Unreal em UTF-16 LE com BOM
        const fs::path u16Ini = stDir / L"GameUserSettings.ini";
        {
            std::ofstream ofs(u16Ini, std::ios::binary);
            const uint8_t bom[2] = {0xFF, 0xFE};
            ofs.write(reinterpret_cast<const char*>(bom), 2);
            const std::wstring wBody = L"[/Script/Engine.GameUserSettings]\r\nResolutionSizeX=2560\r\nResolutionSizeY=1440\r\n";
            ofs.write(reinterpret_cast<const char*>(wBody.data()),
                      static_cast<std::streamsize>(wBody.size() * sizeof(wchar_t)));
        }
        sf::PatchOperation u16Op;
        u16Op.section = "/Script/Engine.GameUserSettings"; u16Op.key = "ResolutionSizeX"; u16Op.iniValue = "{WIDTH}";
        SF_CHECK(sf::ConfigPatcher::patch_ini_file(u16Ini, {u16Op}, tv, &err),
                 "Patched UTF-16 LE BOM Unreal INI cleanly: " + err);
        {
            std::ifstream ifs(u16Ini, std::ios::binary);
            std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            const bool hasBom = raw.size() >= 2 &&
                                static_cast<unsigned char>(raw[0]) == 0xFF &&
                                static_cast<unsigned char>(raw[1]) == 0xFE;
            std::wstring decoded((raw.size() >= 2 ? (raw.size() - 2) / 2 : 0), L'\0');
            if (!decoded.empty()) std::memcpy(decoded.data(), raw.data() + 2, decoded.size() * sizeof(wchar_t));
            SF_CHECK(hasBom && decoded.find(L"ResolutionSizeX=960") != std::wstring::npos &&
                     decoded.find(L"ResolutionSizeY=1440") != std::wstring::npos,
                     "UTF-16 LE Unreal INI preserved FF FE BOM & updated ResolutionSizeX=960");
        }
    }

    // 18B. Fuzzing adversarial do PhotonProtocol (2.500 pacotes aleatórios e bombas de alocação em V18 e V16)
    {
        uint64_t rng = 0x5F17F09E12345678ULL;
        auto next_u32 = [&]() -> uint32_t {
            rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
            return static_cast<uint32_t>(rng);
        };

        const uint64_t t0 = GetTickCount64();
        // Bombas de alocação feitas à mão que alegam 65.535 elementos dentro de payloads de 6-8 bytes
        const std::vector<std::vector<uint8_t>> bombsV18 = {
            {230, 1, 1, 21, 0xFF, 0xFF, 0x03},          // V18 Hashtable cnt=65535
            {230, 1, 1, 20, 3, 3, 0xFF, 0xFF, 0x03},    // V18 Dictionary cnt=65535
            {230, 1, 1, 23, 0xFF, 0xFF, 0x03},          // V18 ObjectArray cnt=65535
            {230, 1, 1, 71, 0xFF, 0xFF, 0x03},          // V18 StringArray cnt=65535
            {230, 1, 1, 74, 0xFF, 0xFF, 0x03},          // V18 CompressedLongArray cnt=65535
        };
        const std::vector<std::vector<uint8_t>> bombsV16 = {
            {230, 0, 1, 1, 'y', 0xFF, 0xFF, 'l'},       // V16 Int64Array cnt=65535
            {230, 0, 1, 1, 'a', 0xFF, 0xFF},            // V16 StringArray cnt=65535
            {230, 0, 1, 1, 'z', 0xFF, 0xFF},            // V16 ObjectArray cnt=65535
            {230, 0, 1, 1, 'h', 0xFF, 0xFF},            // V16 Hashtable cnt=65535
            {230, 0, 1, 1, 'D', 'b', 'b', 0xFF, 0xFF},  // V16 Dictionary cnt=65535
        };
        int bombsRejected = 0;
        for (const auto& b : bombsV18) {
            sf::photon::OperationRequest req{};
            if (!sf::photon::deserialize_operation_request(sf::photon::ProtocolVersion::V18, b.data(), b.size(), req)) {
                ++bombsRejected;
            }
        }
        for (const auto& b : bombsV16) {
            sf::photon::OperationRequest req{};
            if (!sf::photon::deserialize_operation_request(sf::photon::ProtocolVersion::V16, b.data(), b.size(), req)) {
                ++bombsRejected;
            }
        }
        const int totalBombs = static_cast<int>(bombsV18.size() + bombsV16.size());
        SF_CHECK(bombsRejected == totalBombs,
                 "Photon V18/V16 rejected 100% of allocation-bomb payloads (" + std::to_string(bombsRejected) + "/" + std::to_string(totalBombs) + ")");

        std::vector<uint8_t> fuzzBuf;
        for (int iter = 0; iter < 2500; ++iter) {
            const size_t n = next_u32() % 192u;
            fuzzBuf.resize(n);
            for (size_t i = 0; i < n; ++i) fuzzBuf[i] = static_cast<uint8_t>(next_u32() & 0xFFu);

            sf::photon::OperationRequest  req{};
            sf::photon::OperationResponse resp{};
            sf::photon::EventData         ev{};
            sf::photon::InitInfo          init{};
            (void)sf::photon::deserialize_operation_request(sf::photon::ProtocolVersion::V18, fuzzBuf.data(), fuzzBuf.size(), req);
            (void)sf::photon::deserialize_operation_request(sf::photon::ProtocolVersion::V16, fuzzBuf.data(), fuzzBuf.size(), req);
            (void)sf::photon::deserialize_operation_response(sf::photon::ProtocolVersion::V18, fuzzBuf.data(), fuzzBuf.size(), resp);
            (void)sf::photon::deserialize_event_data(sf::photon::ProtocolVersion::V18, fuzzBuf.data(), fuzzBuf.size(), ev);
            (void)sf::photon::parse_init_message(fuzzBuf.data(), fuzzBuf.size(), init);
        }
        const uint64_t elapsed = GetTickCount64() - t0;
        SF_CHECK(elapsed < 4000ULL,
                 "Photon V18/V16 survived 2,500 random fuzz iterations cleanly in " + std::to_string(elapsed) + " ms");
    }

    // 18C. Tortura ao vivo do PhotonLocalServer: overflow de fragmento UDP + fragmentação TCP de 1 byte + sala com 6 jogadores
    {
        sf::photon::PhotonLocalServer srv;
        sf::photon::PhotonServerConfig pcfg;
        pcfg.nameServerPort   = 25158;
        pcfg.masterServerPort = 25155;
        pcfg.gameServerPort   = 25156;
        pcfg.bindAltUdpPorts  = false;
        pcfg.enableTcp        = true;
        pcfg.tcpNamePort      = 24633;
        pcfg.tcpMasterPort    = 24630;
        pcfg.tcpGamePort      = 24631;
        std::string srvErr;
        SF_CHECK(srv.start(pcfg, &srvErr), "Started Photon torture test server: " + srvErr);

        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);

        // 1) Dispara kCmdSendFragment UDP malformado com overflow de offset uint32_t (fragOff=0xFFFFFFF0, chunk=32)
        SOCKET u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (u != INVALID_SOCKET) {
            sockaddr_in dst{};
            dst.sin_family = AF_INET;
            dst.sin_port   = htons(pcfg.nameServerPort);
            inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);

            std::vector<uint8_t> evil(12 + 64, 0);
            evil[0] = 0x00; evil[1] = 0x01; evil[2] = 0x00; evil[3] = 1;  // 1 comando
            evil[12] = 8;   // kCmdSendFragment
            evil[13] = 0;   // canal
            evil[14] = 1;   // confiável
            evil[19] = 64;  // cmdLen = 64 (chunkLen = 32)
            evil[23] = 1;   // relSeq = 1
            evil[27] = 1;   // startSeq = 1
            evil[31] = 2;   // fragCount = 2
            evil[35] = 0;   // fragNum = 0
            evil[39] = 100; // totalLen = 100
            evil[40] = 0xFF; evil[41] = 0xFF; evil[42] = 0xFF; evil[43] = 0xF0;  // fragOff = 0xFFFFFFF0 (overflow!)
            sendto(u, reinterpret_cast<const char*>(evil.data()), static_cast<int>(evil.size()), 0,
                   reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
            closesocket(u);
        }

        // 2) Init TCP fragmentado 1 byte por vez + ping 0xF0 agrupado + OpGetRegions no NameServer
        auto tcp_connect = [](uint16_t port) -> SOCKET {
            SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s == INVALID_SOCKET) return INVALID_SOCKET;
            DWORD rto = 2500;
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
            sockaddr_in sa{};
            sa.sin_family = AF_INET;
            sa.sin_port   = htons(port);
            inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
            if (connect(s, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) != 0) {
                closesocket(s);
                return INVALID_SOCKET;
            }
            return s;
        };
        auto wrap_tcp_fb = [](const std::vector<uint8_t>& payload) -> std::vector<uint8_t> {
            const uint32_t total = static_cast<uint32_t>(7 + payload.size());
            std::vector<uint8_t> f(total, 0);
            f[0] = 0xFB;
            f[1] = static_cast<uint8_t>((total >> 24) & 0xFF);
            f[2] = static_cast<uint8_t>((total >> 16) & 0xFF);
            f[3] = static_cast<uint8_t>((total >> 8) & 0xFF);
            f[4] = static_cast<uint8_t>(total & 0xFF);
            f[5] = 0; f[6] = 0;
            std::memcpy(f.data() + 7, payload.data(), payload.size());
            return f;
        };
        auto read_tcp_frame = [](SOCKET s, std::vector<uint8_t>& outFrame) -> bool {
            outFrame.clear();
            auto recv_exact = [&](uint8_t* dst, size_t n) -> bool {
                size_t got = 0;
                while (got < n) {
                    const int r = recv(s, reinterpret_cast<char*>(dst + got), static_cast<int>(n - got), 0);
                    if (r <= 0) return false;
                    got += static_cast<size_t>(r);
                }
                return true;
            };
            uint8_t tag = 0;
            if (!recv_exact(&tag, 1)) return false;
            if (tag == 0xF0) {
                outFrame.resize(9);
                outFrame[0] = 0xF0;
                return recv_exact(outFrame.data() + 1, 8);
            }
            if (tag == 0xFB) {
                uint8_t hdr[6]{};
                if (!recv_exact(hdr, 6)) return false;
                const uint32_t total = (uint32_t(hdr[0]) << 24) | (uint32_t(hdr[1]) << 16) |
                                       (uint32_t(hdr[2]) << 8) | uint32_t(hdr[3]);
                if (total < 7 || total > 1024 * 1024) return false;
                outFrame.resize(total);
                outFrame[0] = 0xFB;
                std::memcpy(outFrame.data() + 1, hdr, 6);
                return recv_exact(outFrame.data() + 7, total - 7);
            }
            return false;
        };

        SOCKET tc = tcp_connect(pcfg.tcpNamePort);
        SF_CHECK(tc != INVALID_SOCKET, "Photon TCP NameServer survived UDP overflow attack and accepted connection");
        if (tc != INVALID_SOCKET) {
            // Envia ping 0xF0 + Init padrão (0xF3 0x00 0x01 0x08 'S' 'F'...) 1 byte por vez!
            std::vector<uint8_t> initPayload = {0xF3, 0x00, 0x01, 0x08, 0x01, 0x01, 0x00, 'T', 'E', 'S', 'T', 0};
            std::vector<uint8_t> initFrame = wrap_tcp_fb(initPayload);
            std::vector<uint8_t> stream = {0xF0, 0x11, 0x22, 0x33, 0x44};
            stream.insert(stream.end(), initFrame.begin(), initFrame.end());
            for (uint8_t byte : stream) {
                send(tc, reinterpret_cast<const char*>(&byte), 1, 0);
            }
            std::vector<uint8_t> f1, f2;
            const bool gotPong = read_tcp_frame(tc, f1) && f1.size() == 9 && f1[0] == 0xF0 &&
                                 f1[5] == 0x11 && f1[6] == 0x22 && f1[7] == 0x33 && f1[8] == 0x44;
            const bool gotInit = read_tcp_frame(tc, f2) && f2.size() >= 9 && f2[0] == 0xFB && f2[7] == 0xF3 && f2[8] == 0x01;
            SF_CHECK(gotPong && gotInit, "Photon TCP handled 1-byte fragmented + coalesced 0xF0 ping & Init cleanly");
            closesocket(tc);
        }

        // 3) Conecta 6 jogadores TCP simultâneos na MESMA sala do GameServer do Photon!
        std::vector<SOCKET> gsClients(6, INVALID_SOCKET);
        std::vector<int32_t> actorNrs(6, 0);
        auto make_op_frame = [&](uint8_t opCode, const sf::photon::ParamMap& params) {
            sf::photon::OperationRequest req;
            req.opCode = opCode;
            req.params = params;
            auto body = sf::photon::serialize_operation_request(sf::photon::ProtocolVersion::V18, req);
            std::vector<uint8_t> msg(2 + body.size());
            msg[0] = 0xF3; msg[1] = 2;
            std::memcpy(msg.data() + 2, body.data(), body.size());
            return wrap_tcp_fb(msg);
        };
        for (int p = 0; p < 6; ++p) {
            gsClients[p] = tcp_connect(pcfg.tcpGamePort);
            if (gsClients[p] == INVALID_SOCKET) continue;
            std::vector<uint8_t> initPayload = {0xF3, 0x00, 0x01, 0x08, 0x01, 0x01, 0x00, 'S', 'F', '6', 'P', 0};
            auto initF = wrap_tcp_fb(initPayload);
            send(gsClients[p], reinterpret_cast<const char*>(initF.data()), static_cast<int>(initF.size()), 0);
            std::vector<uint8_t> respF;
            read_tcp_frame(gsClients[p], respF);

            // Autentica no GameServer
            sf::photon::ParamMap authP;
            authP[224] = sf::photon::PhotonValue::make_string("sf_6p_app");
            authP[220] = sf::photon::PhotonValue::make_string("1.0");
            authP[225] = sf::photon::PhotonValue::make_string("User" + std::to_string(p + 1));
            auto authF = make_op_frame(230, authP);
            send(gsClients[p], reinterpret_cast<const char*>(authF.data()), static_cast<int>(authF.size()), 0);
            read_tcp_frame(gsClients[p], respF);

            // P1 cria a sala "ROOM_6P", P2..P6 entram em "ROOM_6P"
            sf::photon::ParamMap roomP;
            roomP[255] = sf::photon::PhotonValue::make_string("ROOM_6P");
            auto roomF = make_op_frame(p == 0 ? 227 : 226, roomP);
            send(gsClients[p], reinterpret_cast<const char*>(roomF.data()), static_cast<int>(roomF.size()), 0);
            for (int tries = 0; tries < 10; ++tries) {
                if (!read_tcp_frame(gsClients[p], respF)) break;
                if (respF.size() > 9 && respF[7] == 0xF3 && respF[8] == 3) {
                    sf::photon::OperationResponse orsp;
                    if (sf::photon::deserialize_operation_response(sf::photon::ProtocolVersion::V18, respF.data() + 9, respF.size() - 9, orsp) &&
                        orsp.returnCode == 0 && orsp.params.count(254)) {
                        actorNrs[p] = orsp.params[254].as_int(0);
                    }
                    break;
                }
            }
        }
        bool all6Unique = true;
        for (int p = 0; p < 6; ++p) {
            if (actorNrs[p] != p + 1) all6Unique = false;
        }
        SF_CHECK(all6Unique, "6 simultaneous players joined the same Photon room with ActorNrs 1..6");

        // P1 dispara o evento customizado de código 42 -> P6 recebe!
        sf::photon::ParamMap evP;
        evP[244] = sf::photon::PhotonValue::make_byte(42);
        evP[245] = sf::photon::PhotonValue::make_string("HELLO_FROM_P1_TO_6P");
        evP[246] = sf::photon::PhotonValue::make_byte(0);  // Os demais
        auto evF = make_op_frame(253, evP);
        if (gsClients[0] != INVALID_SOCKET) {
            send(gsClients[0], reinterpret_cast<const char*>(evF.data()), static_cast<int>(evF.size()), 0);
        }
        bool p6GotEvent = false;
        if (gsClients[5] != INVALID_SOCKET) {
            for (int tries = 0; tries < 10; ++tries) {
                std::vector<uint8_t> rf;
                if (!read_tcp_frame(gsClients[5], rf)) break;
                if (rf.size() > 9 && rf[7] == 0xF3 && rf[8] == 4) {
                    sf::photon::EventData ed;
                    if (sf::photon::deserialize_event_data(sf::photon::ProtocolVersion::V18, rf.data() + 9, rf.size() - 9, ed) &&
                        ed.code == 42 && ed.params.count(245) && ed.params[245].as_string() == "HELLO_FROM_P1_TO_6P") {
                        p6GotEvent = true;
                        break;
                    }
                }
            }
        }
        SF_CHECK(p6GotEvent, "6-player Photon room relayed RaiseEvent(42) from Actor 1 -> Actor 6 cleanly");

        for (SOCKET s : gsClients) {
            if (s != INVALID_SOCKET) closesocket(s);
        }
        srv.stop();
        WSACleanup();
    }

    // 18D. Fuzzing de criptografia da DirectNet (1.000 pacotes corrompidos) + 4 streams TCP simultâneos de 16KB pelo túnel criptografado
    {
        std::array<uint8_t, 32> encK{}, macK{};
        SF_CHECK(sf::direct_crypto_derive_keys("0123456789abcdef0123456789abcdef", encK, macK),
                 "Derived DirectNet test keys");
        std::vector<uint8_t> validPkt;
        const std::string sample = "DIRECTNET_FUZZ_SEED_PAYLOAD_0123456789";
        SF_CHECK(sf::direct_crypto_seal(encK, macK, 0x10,
                                        reinterpret_cast<const uint8_t*>(sample.data()), sample.size(), validPkt),
                 "Sealed DirectNet baseline packet");

        uint64_t rng = 0xCAFEBABE87654321ULL;
        auto next_u32 = [&]() -> uint32_t {
            rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
            return static_cast<uint32_t>(rng);
        };
        int rejected = 0;
        for (int i = 0; i < 1000; ++i) {
            std::vector<uint8_t> bad = validPkt;
            if (i % 3 == 0 && !bad.empty()) {
                bad[next_u32() % bad.size()] ^= static_cast<uint8_t>(1u << (next_u32() % 8u));  // inverte 1 bit
            } else if (i % 3 == 1) {
                bad.resize(next_u32() % bad.size());  // trunca
            } else {
                bad.resize(next_u32() % 128u);
                for (auto& b : bad) b = static_cast<uint8_t>(next_u32() & 0xFFu);  // lixo aleatório
            }
            uint8_t mt = 0;
            std::vector<uint8_t> out;
            if (!sf::direct_crypto_open(encK, macK, bad.data(), bad.size(), mt, out)) {
                ++rejected;
            }
        }
        SF_CHECK(rejected == 1000, "DirectNet AEAD rejected 1000/1000 corrupted/flipped/truncated packets");

        // Túnel Host<->Guest ao vivo com 150 pacotes UDP externos de lixo + 4 streams TCP de eco simultâneos de 16KB!
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);

        // Servidor de eco TCP local do lado do Host (127.0.0.1:efêmera)
        SOCKET echoListen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in eAddr{};
        eAddr.sin_family = AF_INET;
        eAddr.sin_addr.s_addr = inet_addr("127.0.0.1");
        eAddr.sin_port = 0;
        bind(echoListen, reinterpret_cast<const sockaddr*>(&eAddr), sizeof(eAddr));
        listen(echoListen, 16);
        int eLen = sizeof(eAddr);
        getsockname(echoListen, reinterpret_cast<sockaddr*>(&eAddr), &eLen);
        const uint16_t echoPort = ntohs(eAddr.sin_port);

        std::atomic<bool> stopEcho{false};
        std::thread echoThr([&]() {
            u_long nb = 1;
            ioctlsocket(echoListen, FIONBIO, &nb);
            std::vector<std::thread> handlers;
            while (!stopEcho.load()) {
                SOCKET c = accept(echoListen, nullptr, nullptr);
                if (c != INVALID_SOCKET) {
                    u_long blk = 0;
                    ioctlsocket(c, FIONBIO, &blk);
                    DWORD rto = 4000;
                    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
                    handlers.emplace_back([c]() {
                        char buf[2048];
                        while (true) {
                            const int n = recv(c, buf, sizeof(buf), 0);
                            if (n <= 0) break;
                            int sent = 0;
                            while (sent < n) {
                                const int w = send(c, buf + sent, n - sent, 0);
                                if (w <= 0) { closesocket(c); return; }
                                sent += w;
                            }
                        }
                        closesocket(c);
                    });
                } else {
                    Sleep(5);
                }
            }
            for (auto& h : handlers) if (h.joinable()) h.join();
        });

        sf::DirectTunnel hostTun, guestTun;
        sf::DirectTunnelConfig hCfg;
        hCfg.tunnelPort       = 0;
        hCfg.probeExternalNat = false;
        hCfg.tryUpnpMap       = false;
        hCfg.steamPort        = 47690;
        hCfg.photonNamePort   = 25258;
        hCfg.photonMasterPort = 25255;
        hCfg.photonGamePort   = 25256;
        std::string derr;
        const bool hostOk = hostTun.start_host(hCfg, &derr);
        SF_CHECK(hostOk, "Started DirectNet Host for multi-stream stress test: " + derr);

        const auto hSt = hostTun.get_status();
        sf::DirectInvite inv{};
        SF_CHECK(sf::DirectNat::decode_direct_invite(hSt.inviteCode, inv), "Decoded SF2 invite for stress test");
        sf::DirectTunnelConfig gCfg = hCfg;
        const bool guestOk = guestTun.start_guest(inv, gCfg, &derr);
        SF_CHECK(guestOk, "Started DirectNet Guest for multi-stream stress test: " + derr);

        // Aguarda o handshake do túnel criptografado
        bool tunReady = false;
        for (int w = 0; w < 60; ++w) {
            if (guestTun.get_status().connected && hostTun.get_status().connected) { tunReady = true; break; }
            Sleep(50);
        }
        SF_CHECK(tunReady, "DirectNet Host<->Guest handshake completed");

        // Dispara 150 pacotes UDP de lixo na porta UDP externa do Host
        if (hSt.boundV4Port != 0) {
            SOCKET junk = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            sockaddr_in jd{};
            jd.sin_family = AF_INET;
            jd.sin_addr.s_addr = inet_addr("127.0.0.1");
            jd.sin_port = htons(hSt.boundV4Port);
            uint8_t gbuf[96]{};
            for (int k = 0; k < 150; ++k) {
                gbuf[0] = 'S'; gbuf[1] = 'F'; gbuf[2] = 2; gbuf[3] = static_cast<uint8_t>(k);
                sendto(junk, reinterpret_cast<const char*>(gbuf), sizeof(gbuf), 0,
                       reinterpret_cast<const sockaddr*>(&jd), sizeof(jd));
            }
            closesocket(junk);
        }

        // Pede uma porta de relay TCP dinâmica via Control RPC do Guest e roda 4 streams TCP simultâneos de 16KB!
        // (protocolo v3: o Host só aceita TCP para portas anunciadas, então o eco entra como porta dinâmica)
        hostTun.add_dynamic_game_port(echoPort);
        uint16_t relayPort = 0;
        const uint16_t gCtrl = guestTun.control_rpc_port();
        if (tunReady && gCtrl != 0) {
            SOCKET rpc = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            DWORD rto = 1000;
            setsockopt(rpc, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
            uint8_t req[12] = {'S','F','C','P', 1, 1, static_cast<uint8_t>(echoPort >> 8), static_cast<uint8_t>(echoPort & 0xFF), 0,0,0,77};
            sockaddr_in ca{};
            ca.sin_family = AF_INET;
            ca.sin_addr.s_addr = inet_addr("127.0.0.1");
            ca.sin_port = htons(gCtrl);
            sendto(rpc, reinterpret_cast<const char*>(req), sizeof(req), 0, reinterpret_cast<const sockaddr*>(&ca), sizeof(ca));
            uint8_t resp[32]{};
            if (recvfrom(rpc, reinterpret_cast<char*>(resp), sizeof(resp), 0, nullptr, nullptr) >= 12 && resp[4] == 1) {
                relayPort = static_cast<uint16_t>((uint16_t(resp[6]) << 8) | resp[7]);
            }
            closesocket(rpc);
        }
        SF_CHECK(relayPort != 0, "DirectNet Control RPC allocated dynamic TCP relay port " + std::to_string(relayPort));

        std::atomic<int> streamsPassed{0};
        if (relayPort != 0) {
            std::vector<std::thread> clients;
            for (int sIdx = 0; sIdx < 4; ++sIdx) {
                clients.emplace_back([&, sIdx]() {
                    constexpr size_t kPayloadSz = 16384;
                    std::vector<uint8_t> tx(kPayloadSz);
                    for (size_t i = 0; i < kPayloadSz; ++i) {
                        tx[i] = static_cast<uint8_t>((i * 31u + static_cast<size_t>(sIdx) * 17u) & 0xFFu);
                    }
                    SOCKET cs = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                    if (cs == INVALID_SOCKET) return;
                    DWORD rto = 5000;
                    setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));
                    sockaddr_in da{};
                    da.sin_family = AF_INET;
                    da.sin_addr.s_addr = inet_addr("127.0.0.1");
                    da.sin_port = htons(relayPort);
                    if (connect(cs, reinterpret_cast<const sockaddr*>(&da), sizeof(da)) == 0) {
                        size_t sent = 0;
                        while (sent < tx.size()) {
                            const int w = send(cs, reinterpret_cast<const char*>(tx.data() + sent),
                                               static_cast<int>(tx.size() - sent), 0);
                            if (w <= 0) break;
                            sent += static_cast<size_t>(w);
                        }
                        std::vector<uint8_t> rx(kPayloadSz, 0);
                        size_t got = 0;
                        while (got < rx.size()) {
                            const int r = recv(cs, reinterpret_cast<char*>(rx.data() + got),
                                               static_cast<int>(rx.size() - got), 0);
                            if (r <= 0) break;
                            got += static_cast<size_t>(r);
                        }
                        if (sent == kPayloadSz && got == kPayloadSz && tx == rx) {
                            streamsPassed.fetch_add(1);
                        }
                    }
                    closesocket(cs);
                });
            }
            for (auto& c : clients) if (c.joinable()) c.join();
        }
        SF_CHECK(streamsPassed.load() == 4,
                 "DirectNet echoed 4/4 concurrent 16KB encrypted TCP streams byte-for-byte after 150 garbage UDP packets");

        guestTun.stop();
        hostTun.stop();
        stopEcho.store(true);
        closesocket(echoListen);
        if (echoThr.joinable()) echoThr.join();
        WSACleanup();
    }

    // 18E. Tortura exaustiva de limites do LayoutMath (monitores minúsculos/negativos/4K/ultrawide, gaps extremos, 1..12P, zero sobreposição)
    {
        const std::vector<sf::MonitorInfo> extremeMons = {
            {0, L"M_TINY",  "Tiny",      {0, 0, 320, 240},       {0, 0, 320, 220},       96, 96, true},
            {1, L"M_NEG",   "LeftNeg",   {-1920, 0, 1920, 1080}, {-1920, 0, 1920, 1040}, 96, 96, false},
            {2, L"M_UW",    "Ultrawide", {1920, 0, 3440, 1440},  {1920, 0, 3440, 1400},  96, 96, false},
            {3, L"M_4K",    "4K",        {5360, 0, 3840, 2160},  {5360, 0, 3840, 2120},  144, 144, false},
        };
        const int gaps[] = {-10, 0, 8, 500};
        const sf::AspectFitMode aspects[] = {
            sf::AspectFitMode::FillSlot, sf::AspectFitMode::Fit16x9, sf::AspectFitMode::Fit16x10,
            sf::AspectFitMode::Fit21x9,  sf::AspectFitMode::Fit4x3
        };
        bool allValid = true;
        bool zeroOverlaps = true;
        int combosChecked = 0;

        for (const auto& mon : extremeMons) {
            for (int cnt = 1; cnt <= 6; ++cnt) {
                for (int g : gaps) {
                    for (auto lay : sf::valid_monitor_layouts_for_count(cnt)) {
                        for (auto asp : aspects) {
                            const auto rects = sf::compute_single_monitor_rects(mon.fullRect, cnt, lay, g, asp);
                            ++combosChecked;
                            if (static_cast<int>(rects.size()) != cnt) { allValid = false; continue; }
                            for (size_t i = 0; i < rects.size(); ++i) {
                                const auto& r = rects[i];
                                if (r.width <= 0 || r.height <= 0 ||
                                    r.x < mon.fullRect.x || r.y < mon.fullRect.y ||
                                    r.x + r.width > mon.fullRect.x + mon.fullRect.width ||
                                    r.y + r.height > mon.fullRect.y + mon.fullRect.height) {
                                    allValid = false;
                                }
                                for (size_t j = i + 1; j < rects.size(); ++j) {
                                    const auto& o = rects[j];
                                    const bool ov = (r.x < o.x + o.width && r.x + r.width > o.x &&
                                                     r.y < o.y + o.height && r.y + r.height > o.y);
                                    if (ov) zeroOverlaps = false;
                                }
                            }
                        }
                    }
                }
            }
        }
        SF_CHECK(allValid && zeroOverlaps && combosChecked >= 1000,
                 "LayoutMath passed " + std::to_string(combosChecked) + " extreme monitor/gap/aspect combos with 0 invalid rects and 0 overlaps");
    }

    // 18F. Segurança de truncamento multibyte UTF-8 no RetroBat, nomes reservados do DOS no Windows e escape de XML
    {
        const std::string longUtf8 =
            "Aventura Epica de Acao e Exploracao com Acentos: Coracao, Dragao, Missao, Edicao Definitiva™ 日本語テスト 2026!";
        const std::string stem = sf::RetroBatSync::sanitize_rom_stem(longUtf8);
        bool validUtf8Json = false;
        try {
            nlohmann::json j = {{"name", stem}};
            (void)j.dump();
            validUtf8Json = true;
        } catch (...) {}
        SF_CHECK(validUtf8Json && stem.size() <= 88 && !stem.empty(),
                 "RetroBat sanitize_rom_stem truncated multi-byte UTF-8 cleanly without splitting codepoints");
        SF_CHECK(sf::RetroBatSync::sanitize_rom_stem("CON") == "CON Game" &&
                 sf::RetroBatSync::sanitize_rom_stem("nul") == "nul Game" &&
                 sf::RetroBatSync::sanitize_rom_stem("COM1") == "COM1 Game" &&
                 sf::RetroBatSync::sanitize_rom_stem("LPT9") == "LPT9 Game",
                 "RetroBat sanitize_rom_stem guarded Windows reserved DOS filenames (CON/NUL/COM1/LPT9)");
        const std::string esc = sf::RetroBatSync::xml_escape("Tom & Jerry <1> \"2\" '3'\x07");
        SF_CHECK(esc == "Tom &amp; Jerry &lt;1&gt; &quot;2&quot; &apos;3&apos;",
                 "RetroBat xml_escape escaped all 5 XML entities and stripped control chars");
    }
}

}  // namespace

#include "test_melhorias_hook.inc"
#include "test_melhorias_core.inc"
#include "test_melhorias_rede.inc"
#include "test_melhorias_ui.inc"
#include "test_revisao_dez.inc"
#include "test_directnet_campo.inc"
#include "test_caca_bugs.inc"
#include "test_jogos_antigos.inc"
int main(int argc, char** argv) {
    sf::Logger::instance().init(fs::temp_directory_path() / L"SplitForgeTestLogs");

    // --rede: só os testes de campo do DirectNet (rápido para repetir enquanto mexe no túnel)
    if (argc > 1 && std::string(argv[1]) == "--caca") {
        const fs::path cacaRoot = fs::temp_directory_path() / L"SplitForgeCacaTests";
        sf::WorkspaceBuilder::safe_remove_tree(cacaRoot);
        std::error_code cec;
        fs::create_directories(cacaRoot, cec);
        test_caca_bugs(cacaRoot);
        sf::WorkspaceBuilder::safe_remove_tree(cacaRoot);
        std::cout << "SUMARIO " << g_passed << " ok, " << g_failed << " falhas\n";
        return (g_failed == 0) ? 0 : 1;
    }
    if (argc > 1 && std::string(argv[1]) == "--antigos") {
        const fs::path antRoot = fs::temp_directory_path() / L"SplitForgeAntigosTests";
        sf::WorkspaceBuilder::safe_remove_tree(antRoot);
        std::error_code aec;
        fs::create_directories(antRoot, aec);
        test_jogos_antigos(antRoot);
        sf::WorkspaceBuilder::safe_remove_tree(antRoot);
        std::cout << "SUMARIO " << g_passed << " ok, " << g_failed << " falhas\n";
        return (g_failed == 0) ? 0 : 1;
    }
    if (argc > 1 && std::string(argv[1]) == "--rede") {
        test_directnet_campo();
        std::cout << "\n=== SplitForge Test Summary: " << g_passed << " passed, " << g_failed << " failed ===\n";
        return (g_failed == 0) ? 0 : 1;
    }

    const fs::path tempRoot = fs::temp_directory_path() / L"SplitForgeUnitTests";
    std::error_code ec;
    sf::WorkspaceBuilder::safe_remove_tree(tempRoot);
    fs::create_directories(tempRoot, ec);

    test_layout_math_and_xinput();
    test_vdf_and_steam_parser();
    test_json_and_ini_patcher(tempRoot);
    test_backup_journal_and_guardrails(tempRoot);
    test_ntfs_workspace_and_safe_cleanup(tempRoot);
    test_live_dll_injection_and_hooks(tempRoot);
    test_lan_network_and_remote_friends(tempRoot);
    test_photon_crypto_protocol_and_live_server();
    test_fast_library_cache_and_parallel_journal(tempRoot);
    test_self_contained_runtime_and_live_steam_lan_multiplayer(tempRoot);
    test_directnet_zero_vpn_end_to_end_proof(tempRoot);
    test_library_hygiene_art_and_external_discovery(tempRoot);
    test_steamstub_drm_eos_and_inplace_workspace(tempRoot);
    test_nucleus_universal_multiplayer_suite(tempRoot);
    test_low_end_optimization_and_retrobat_sync(tempRoot);
    test_six_player_and_multi_monitor_suite(tempRoot);
    test_cross_game_hardening_suite(tempRoot);
    test_stress_fuzz_and_edge_cases_suite(tempRoot);
    test_melhorias_core(tempRoot);

    test_melhorias_hook(tempRoot);
    test_melhorias_rede(tempRoot);
    test_melhorias_ui(tempRoot);
    test_revisao_dez(tempRoot);
    test_directnet_campo();
    test_caca_bugs(tempRoot);
    test_jogos_antigos(tempRoot);
    sf::WorkspaceBuilder::safe_remove_tree(tempRoot);

    std::cout << "\n=== SplitForge Test Summary: " << g_passed << " passed, " << g_failed << " failed ===\n";
    return (g_failed == 0) ? 0 : 1;
}
