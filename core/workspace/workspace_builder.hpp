#pragma once

#include "core/profile/game_profile.hpp"

#include <filesystem>
#include <string>

namespace sf {

struct InstanceWorkspace {
    int                   playerIndex = 0;
    std::filesystem::path rootDir;          // e.g. D:\SplitForgeInstances\sons_of_the_forest\Player1
    std::filesystem::path gameLinkDir;      // rootDir\game
    std::filesystem::path executablePath;   // gameLinkDir\<rel exe>
    std::filesystem::path profileDir;       // rootDir\_profile (persistent saves/configs!)
    std::filesystem::path appDataDir;
    std::filesystem::path localAppDataDir;
    std::filesystem::path localAppDataLowDir;
    std::filesystem::path documentsDir;

    size_t junctionsCreated = 0;
    size_t hardlinksCreated = 0;
    size_t filesCopied      = 0;
    bool   inPlace          = false;  // True when running directly from real gameInstallDir (NEVER delete gameLinkDir!)
};

class WorkspaceBuilder {
public:
    // Computes default instance base root on the SAME drive as gameInstallDir (for zero-admin hardlinks)
    static std::filesystem::path resolve_instance_root(const std::filesystem::path& gameInstallDir,
                                                       const std::filesystem::path& customRootOverride,
                                                       const std::string& profileId,
                                                       int playerIndex);

    // Creates an unprivileged NTFS directory junction (IO_REPARSE_TAG_MOUNT_POINT)
    static bool create_directory_junction(const std::filesystem::path& linkPath,
                                          const std::filesystem::path& targetDir,
                                          std::string* outErr = nullptr);

    // Safely removes a directory tree WITHOUT EVER recursing into NTFS junctions or symlinks
    static bool safe_remove_tree(const std::filesystem::path& rootPath, std::string* outErr = nullptr);

    // Builds an isolated per-player workspace using NTFS junctions + hardlinks + targeted copies
    static bool build_instance_workspace(const std::filesystem::path& gameInstallDir,
                                         const std::filesystem::path& gameExePath,
                                         const GameProfile& profile,
                                         const std::filesystem::path& customRootOverride,
                                         int playerIndex,
                                         InstanceWorkspace& outWs,
                                         std::string* outErr = nullptr);

    // Cleans up game junctions/hardlinks after a session while optionally keeping _profile saves
    static bool cleanup_workspace(const InstanceWorkspace& ws,
                                  bool keepPlayerSaves,
                                  std::string* outErr = nullptr);
};

}  // namespace sf
