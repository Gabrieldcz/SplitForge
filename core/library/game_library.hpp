#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace sf {

enum class PeArch {
    Unknown = 0,
    X86     = 1,
    X64     = 2,
};

inline const char* pe_arch_name(PeArch a) {
    switch (a) {
        case PeArch::X64: return "x64";
        case PeArch::X86: return "x86";
        default:          return "unknown";
    }
}

enum class GameSource {
    Steam  = 0,
    Manual = 1,
    Folder = 2,
};

struct GameEntry {
    std::string           id;             // Stable identifier (steam_<appid> or custom_<slug>)
    std::string           name;
    uint32_t              steamAppId = 0; // 0 for non-Steam games
    GameSource            source     = GameSource::Manual;
    std::filesystem::path installDir;
    std::filesystem::path executablePath;
    std::string           steamApiRelPath;  // Detected relative path to steam_api64.dll / steam_api.dll if present
    std::string           engineHint;       // "unity", "unreal", "generic"
    PeArch                arch = PeArch::Unknown;
    bool                  hasOnlineFix     = false;
    bool                  hasCloudNetSdk   = false;  // Photon / EOS detected
    bool                  hasEosSdk        = false;  // Epic Online Services (EOSSDK-Win64-Shipping.dll / RedpointEOS) detected
    bool                  hasGalaxySdk     = false;  // GOG Galaxy SDK (Galaxy64.dll / Galaxy.dll) detected
    bool                  hasPhotonSdk     = false;  // Photon3Unity3D / PhotonRealtime / PUN detected (Mono or IL2CPP)
    bool                  hasDirectLanSdk  = false;  // Mirror / FishNet / Unity Netcode / LiteNetLib / ENet / Unreal LAN
    bool                  hasSteamStubDrm  = false;  // PE EntryPoint inside Valve SteamStub .bind section (error 3:0000065432 under ColdClient)
    std::string           matchedProfileId;
};

struct AppSettings {
    std::filesystem::path              coldClientDir;       // gbe_fork ColdClient folder containing steamclient64.dll
    std::filesystem::path              goldbergDir;         // Classic Goldberg folder containing steam_api64.dll
    std::filesystem::path              customInstanceRoot;  // Empty = same drive as game (<Drive>:\SplitForgeInstances)
    bool                               keepPlayerSaves = true;
    std::vector<std::filesystem::path> extraSteamLibraries;
    std::vector<std::filesystem::path> customScanFolders;
    std::vector<std::filesystem::path> manualExecutables;
    std::vector<std::string>           hiddenGameIds;
    bool                               autoScanExternalGames     = true;  // Auto-discover Epic, GOG, Xbox, Games/Jogos & standalone downloads

    // Remote Friends & Multi-PC LAN/VPN settings (4 local split-screen + remote friend PCs in other states!)
    std::vector<std::string>           remotePeerIps;
    int                                steamAccountOffset        = 0;     // 0 = Host (P1..P4), 4/8/12 = Remote Guest PCs
    bool                               autoBroadcastLocalSubnets = true;  // Include Ethernet/Wi-Fi/VPN subnet broadcasts
    int                                aspectFitMode             = 0;     // 0=16:9 Sem Cortes (default), 1=16:10, 2=21:9, 3=4:3, 4=FillSlot
    bool                               simultaneousLaunch        = true;  // True = prepare in parallel and open all instances at once
    bool                               lowPowerMode              = true;  // True = event-driven 0% GPU idle/minimized + VRAM/RAM trim for weak PCs
    int                                uiScalePercent            = 0;     // 0 = Auto DPI/monitor scale, or explicit 100/115/125/140/150

    // Session-scoped global hotkeys (Modifiers: MOD_CONTROL=2, MOD_ALT=1, MOD_SHIFT=4)
    uint32_t repositionMod = 0x0002;  // MOD_CONTROL
    uint32_t repositionVk  = 'R';
    uint32_t stopAllMod    = 0x0002;  // MOD_CONTROL
    uint32_t stopAllVk     = 'Q';
};

PeArch detect_pe_arch(const std::filesystem::path& filePath);
bool detect_steamstub_drm(const std::filesystem::path& filePath);
std::string detect_engine_hint(const std::filesystem::path& installDir, const std::filesystem::path& exePath);
std::string find_steam_api_relative(const std::filesystem::path& installDir);
std::filesystem::path pick_main_executable(const std::filesystem::path& gameDir);
uint32_t detect_steam_appid_from_folder(const std::filesystem::path& installDir,
                                        const std::filesystem::path& exePath = {});
bool has_real_game_fingerprint(const std::filesystem::path& gameDir,
                               const std::filesystem::path& exePath,
                               bool strict = true);

class GameLibrary {
public:
    bool load_settings(const std::filesystem::path& settingsPath, AppSettings& outSettings);
    bool save_settings(const std::filesystem::path& settingsPath, const AppSettings& settings);

    // Discovers Steam libraries safely (validating HKCU SteamPath and falling back to standard paths)
    std::vector<std::filesystem::path> discover_steam_library_roots(const AppSettings& settings);

    // Builds the combined list of Steam + custom scanned + manually added games (cached on disk for instant startup)
    std::vector<GameEntry> scan_all_games(const AppSettings& settings,
                                          const std::filesystem::path& cachePath = {},
                                          bool forceRescan = false);

    // Builds a single GameEntry from any arbitrary executable path (Steam or non-Steam)
    static GameEntry build_entry_from_exe(const std::filesystem::path& exePath, GameSource src = GameSource::Manual);

    // Parses a single libraryfolders.vdf file into library root paths (exposed for unit tests)
    static std::vector<std::filesystem::path> parse_library_folders_vdf(const std::filesystem::path& vdfPath);

    // Parses an appmanifest_*.acf file into a GameEntry (exposed for unit tests)
    static bool parse_app_manifest_acf(const std::filesystem::path& acfPath,
                                       const std::filesystem::path& libraryRoot,
                                       GameEntry& outEntry);

    // Checks common local locations for Goldberg/gbe_fork DLLs (read-only hint)
    static std::filesystem::path autodetect_goldberg_dir();
    static std::filesystem::path autodetect_coldclient_dir();
};

}  // namespace sf
