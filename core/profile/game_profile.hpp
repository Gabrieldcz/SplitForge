#pragma once

#include "core/library/game_library.hpp"
#include "shared/ipc_protocol.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace sf {

struct PatchOperation {
    // For JSON dot-path upsert
    std::string    path;
    nlohmann::json value;

    // For JSON array-of-objects match & upsert (e.g. SonsGameSettings.cfg _settings[Name=...])
    std::string    arrayPath;
    std::string    matchKey;
    std::string    matchValue;
    nlohmann::json setFields;  // JSON object of fields to set/create on matched item

    // For INI
    std::string    section;
    std::string    key;
    std::string    iniValue;

    // For HKCU Registry
    std::string    regValueName;
    std::string    regValueType;  // "dword" or "sz"
    std::string    regValue;
};

struct ConfigPatchRule {
    std::string                 type;   // "json", "ini", "registry"
    std::string                 scope;  // "instance_file", "redirect_local_low", "redirect_app_data",
                                        // "redirect_local_app_data", "redirect_documents", "host_file", "hkcu"
    std::string                 target; // Relative path or HKCU subkey
    std::vector<PatchOperation> operations;
};

struct SeedFileRule {
    std::string scope;        // "redirect_local_low", "redirect_app_data", "redirect_local_app_data", "redirect_documents"
    std::string relativePath; // e.g., "Endnight/SonsOfTheForest/SonsGameSettings.cfg"
};

struct ProfileHooks {
    bool enableXInputIsolation       = true;
    bool enableRawInputFilter        = false;
    bool blockKbmForGamepadSlots     = true;
    bool enableFakeFocus             = true;
    bool enableWindowClamp           = true;
    bool enableCursorClipClamp       = true;
    bool enablePathRedirect          = true;
    bool enableAudioRoute            = true;
    bool enableCrashHandler          = true;
    bool enableMutexIsolate          = true;
    bool enableGameRegIsolate        = true;
    bool enableDxgiNoFullscreen      = true;
    bool enableLanSocketBridge       = true;
    bool enableVirtualLoopbackIp     = false;  // Native ForceBindIP: unique 127.0.0.1..4 per player
    bool enableIdentityIsolate       = true;   // Unique GetUserName / GetComputerName / gethostname per player
    bool stripBorders                = true;
    bool windowGuardian              = true;
};

struct ProfileSteamEmu {
    bool                     enabled                 = false;
    std::string              mode                    = "coldclient";  // "coldclient" or "replace_api"
    bool                     allowExternalInternet   = true;          // disable_lan_only=1 (prevents blocking Photon/EOS/Tailscale/Radmin/WAN!)
    bool                     enableLocalPhotonServer = false;         // Embedded UDP 5058/5055/5056 Photon server + in-process DNS redirect (fixes error 32755!)
    bool                     requireSteamClosed      = false;
    std::string              steamApiRelPath;   // e.g. "SonsOfTheForest_Data/Plugins/x86_64/steam_api64.dll"
    uint64_t                 baseSteamId           = 76561197960287930ULL;
    uint16_t                 listenPortBase        = 47584;  // Shared LAN discovery UDP port across all local & remote instances
    std::vector<std::string> customBroadcasts      = {"127.0.0.1"};
    bool                     offline               = false;
};

struct ProfileWorkspace {
    std::vector<std::string> copyFiles;
    std::vector<std::string> copyDirs;
    std::vector<std::string> excludeNames;
    bool                     excludeOnlineFix = false;
    bool                     launchInPlace    = false;  // Run from real install dir (avoids SteamStub 3:0000065432 while isolating saves & hooks)
};

struct GameProfile {
    int                          schemaVersion = 1;
    std::string                  id;
    std::string                  name;
    uint32_t                     steamAppId = 0;
    std::string                  executableName;   // Filename match (e.g. "SonsOfTheForest.exe")
    std::string                  engine = "generic";
    std::vector<std::string>     launchArgs;
    int                          launchDelayMs = 0;  // 0 = simultaneous launch across all split-screen instances
    bool                         checkFirewall = true;

    ProfileHooks                 hooks;
    ProfileWorkspace             workspace;
    ProfileSteamEmu              steamEmu;
    std::vector<SeedFileRule>    seedFiles;
    std::vector<ConfigPatchRule> configPatches;

    std::filesystem::path        sourcePath;  // Where this profile JSON was loaded from
};

struct TemplateVars {
    int32_t     width       = 1280;
    int32_t     height      = 720;
    int32_t     x           = 0;
    int32_t     y           = 0;
    int32_t     playerIndex = 0;  // 0-based
    std::string playerName  = "Player1";
    uint64_t    steamId     = 76561197960287930ULL;
    std::string instanceDir;
    std::string saveDir;
};

std::string    expand_template_string(const std::string& input, const TemplateVars& vars);
nlohmann::json expand_template_json(const nlohmann::json& val, const TemplateVars& vars);

class ProfileManager {
public:
    std::vector<GameProfile> load_all_profiles(const std::vector<std::filesystem::path>& dirs);
    static bool load_profile_file(const std::filesystem::path& path, GameProfile& outProfile, std::string* outErr = nullptr);
    static bool save_profile_file(const std::filesystem::path& path, const GameProfile& profile, std::string* outErr = nullptr);

    static GameProfile make_default_profile_for_game(const GameEntry& game);
    static const GameProfile* match_profile(const std::vector<GameProfile>& profiles, const GameEntry& game);
};

}  // namespace sf
