#pragma once

#include "core/library/game_library.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace sf {

struct RetroBatGameEntry {
    int                   schemaVersion = 1;
    std::string           action        = "launch_game";  // "launch_game", "sync", "open_gui"
    std::string           gameId;
    std::string           name;
    std::filesystem::path executablePath;
    std::filesystem::path installDir;
    uint32_t              steamAppId    = 0;
    std::string           engine        = "generic";
    std::string           arch          = "x64";
    std::string           networkMode;
    bool                  hasPhoton     = false;
    bool                  hasEos        = false;
    bool                  hasGalaxy     = false;
    bool                  hasSteamStub  = false;
    std::string           pcName;
    std::filesystem::path retrobatRoot;
};

struct RetroBatSyncReport {
    bool                  ok            = false;
    bool                  changed       = false;
    int                   gamesSynced   = 0;
    int                   staleRemoved  = 0;
    int                   artCopied     = 0;
    int                   skipped32Bit  = 0;
    bool                  esNotified    = false;
    std::string           pcName;
    std::filesystem::path romsDir;
    std::filesystem::path gamelistPath;
    std::string           error;
};

struct RetroBatInstallReport {
    bool                  ok                  = false;
    bool                  copiedRuntime       = false;
    bool                  wroteSystemCfg      = false;
    bool                  wroteStartupScripts = false;
    bool                  installedCarbonArt  = false;
    bool                  installedArtflixArt = false;
    RetroBatSyncReport    syncReport;
    std::filesystem::path retrobatRoot;
    std::string           error;
};

class RetroBatSync {
public:
    // Auto-detects any connected RetroBat root drive or folder (e.g. E:\, F:\, C:\RetroBat, D:\RetroBat)
    static std::vector<std::filesystem::path> find_connected_retrobat_roots();

    // Checks whether a folder looks like a valid RetroBat root (RetroBat.exe or emulationstation\emulationstation.exe)
    static bool is_valid_retrobat_root(const std::filesystem::path& rootDir);

    // Parses a .splitforge JSON descriptor file launched from EmulationStation / RetroBat
    static bool load_entry_file(const std::filesystem::path& entryPath,
                                RetroBatGameEntry& outEntry,
                                std::string* outErr = nullptr);

    // Scans the currently connected Windows PC and syncs supported 64-bit games into <retrobatRoot>/roms/splitforge
    // with artwork, gamelist.xml (preserving playcount/gametime/favorites), and stale cleanup from other PCs.
    static RetroBatSyncReport sync_drive(const std::filesystem::path& retrobatRoot,
                                         const AppSettings& settings,
                                         bool notifyEmulationStation = false,
                                         const std::filesystem::path& libraryCachePath = {});

    // Pure helper for unit testing: syncs an explicit list of discovered games without scanning host drives
    static RetroBatSyncReport sync_games_to_drive(const std::filesystem::path& retrobatRoot,
                                                  const std::vector<GameEntry>& games,
                                                  const std::vector<std::filesystem::path>& steamCacheDirs,
                                                  bool notifyEmulationStation = false);

    // Installs SplitForge as a native standalone console inside RetroBat (portable emulators\splitforge\,
    // es_systems_splitforge.cfg drop-in, startup/update-gamelist sync scripts, and Carbon + ARTFLIX theme art).
    static RetroBatInstallReport install_integration(const std::filesystem::path& retrobatRoot,
                                                     const std::filesystem::path& splitForgeBinDir,
                                                     const AppSettings& settings,
                                                     bool notifyEmulationStation = false);

    // Sends a fast non-blocking HTTP GET http://127.0.0.1:1234/reloadgames to refresh EmulationStation live
    static bool notify_emulationstation_reload();

    static std::string xml_escape(const std::string& raw);
    static std::string sanitize_rom_stem(const std::string& name);
};

}  // namespace sf
