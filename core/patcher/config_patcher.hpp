#pragma once

#include "core/patcher/backup_journal.hpp"
#include "core/profile/game_profile.hpp"

#include <filesystem>
#include <string>

namespace sf {

struct PatchScopeDirs {
    std::filesystem::path instanceDir;
    std::filesystem::path redirectAppData;
    std::filesystem::path redirectLocalAppData;
    std::filesystem::path redirectLocalAppDataLow;
    std::filesystem::path redirectDocuments;
};

class ConfigPatcher {
public:
    // Applies structured JSON operations (dot-path upsert & array-of-objects match-upsert)
    static bool patch_json_file(const std::filesystem::path& filePath,
                                const std::vector<PatchOperation>& ops,
                                const TemplateVars& vars,
                                std::string* outErr = nullptr);

    // Applies INI section/key upsert while preserving comments and formatting
    static bool patch_ini_file(const std::filesystem::path& filePath,
                               const std::vector<PatchOperation>& ops,
                               const TemplateVars& vars,
                               std::string* outErr = nullptr);

    // Applies guarded HKCU registry upsert (always records backup in journal first)
    static bool patch_hkcu_registry(const std::string& subkey,
                                    const std::vector<PatchOperation>& ops,
                                    const TemplateVars& vars,
                                    BackupJournal& journal,
                                    std::string* outErr = nullptr);

    // Seeds isolated per-player profile files from host known folders (read-only copy, only if absent)
    static void seed_isolated_files(const GameProfile& profile, const PatchScopeDirs& dirs);

    // Applies all declarative patch rules in a GameProfile for one player instance
    static bool apply_profile_patches(const GameProfile& profile,
                                      const PatchScopeDirs& dirs,
                                      const TemplateVars& vars,
                                      BackupJournal& journal,
                                      std::string* outErr = nullptr);
};

}  // namespace sf
